
#include <cc_debug.h>
#include <cc_define.h>
#include <cc_log.h>
#include <cc_mm.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>
#include <time/cc_timer.h>

#include "bench_storage.h"
#include "reader.h"

/*
 * Optional mlog-only diagnostics hook. Other engines do not define it; the
 * weak reference keeps trace_replay generic.
 */
void item_debug_emit_bottleneck_summary(void) __attribute__((weak));
void mlog_debug_emit_gc_summary(void) __attribute__((weak));

#define N_MAX_THREAD 128

#ifndef TRACE_BOX_LATENCY
#define TRACE_BOX_LATENCY 0
#endif

#ifndef TRACE_BOX_LATENCY_SAMPLE_SHIFT
#define TRACE_BOX_LATENCY_SAMPLE_SHIFT 10u
#endif

#define TRACE_BOX_LATENCY_SAMPLE_STRIDE (1ULL << TRACE_BOX_LATENCY_SAMPLE_SHIFT)

volatile static bool start = false;
volatile static bool stop = false;
static char val_array[MAX_VAL_LEN];
static int n_thread;
static struct reader *readers[N_MAX_THREAD];
static int time_speedup;
static uint32_t max_trace_time_sec;
volatile int64_t op_cnt[op_invalid];
volatile static uint64_t n_req = 0;
volatile static uint64_t n_get_req = 0;
volatile static uint64_t n_miss = 0;
#ifndef TRACE_SET_FAIL_STATS
#define TRACE_SET_FAIL_STATS 1
#endif
#if TRACE_SET_FAIL_STATS
volatile static uint64_t n_set_req = 0;
volatile static uint64_t n_set_fail = 0;
#endif

static delta_time_i default_ttls[100];
static const char *trace_progname = NULL;

#if TRACE_BOX_LATENCY
typedef enum {
  trace_lat_kind_get = 0,
  trace_lat_kind_set = 1,
  trace_lat_kind_hash_get = 2,
  trace_lat_kind_hash_set = 3,
  trace_lat_kind_invalid = 4,
} trace_lat_kind_e;

typedef struct {
  uint64_t sample_idx;
  uint32_t latency_ns;
  uint8_t kind;
} trace_lat_sample_st;

typedef struct {
  uint32_t *data;
  size_t n;
  size_t cap;
} trace_lat_vec_st;

#define TRACE_LAT_FLUSH_N 4096u

static const char *trace_lat_kind_names[trace_lat_kind_invalid] = {
    "get", "set", "hash_get", "hash_set"};
static char trace_lat_trace_name[128] = "trace";
static pthread_mutex_t trace_lat_agg_mtx = PTHREAD_MUTEX_INITIALIZER;
static trace_lat_vec_st trace_lat_agg[trace_lat_kind_invalid];

static __thread FILE *g_trace_lat_fp = NULL;
static __thread uint64_t g_trace_lat_seq = 0;
static __thread trace_lat_sample_st g_trace_lat_buf[TRACE_LAT_FLUSH_N];
static __thread uint32_t g_trace_lat_buf_n = 0;
static __thread uint64_t g_trace_lat_active_sample_idx = 0;
static __thread uint8_t g_trace_lat_active = 0;
static __thread uint8_t g_trace_lat_active_outer_kind = trace_lat_kind_invalid;
static __thread trace_lat_vec_st g_trace_lat_samples[trace_lat_kind_invalid];

static const char *
trace_prog_basename(const char *path) {
  const char *base = path;
  if (base == NULL || *base == '\0') {
    return "trace_replay";
  }
  const char *slash = strrchr(base, '/');
  return slash == NULL ? base : slash + 1;
}

static void
trace_lat_sanitize_label(char *dst, size_t dst_cap, const char *src) {
  if (dst_cap == 0) {
    return;
  }

  if (src == NULL || *src == '\0') {
    src = "trace";
  }

  size_t out = 0;
  while (*src != '\0' && out + 1 < dst_cap) {
    unsigned char c = (unsigned char)*src++;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
      dst[out++] = (char)c;
    } else {
      dst[out++] = '_';
    }
  }
  if (out == 0) {
    dst[out++] = 't';
  }
  dst[out] = '\0';
}

static bool
trace_lat_vec_append(trace_lat_vec_st *vec, uint32_t value) {
  if (vec->n == vec->cap) {
    size_t new_cap = vec->cap == 0 ? 4096u : vec->cap << 1;
    uint32_t *new_data = cc_realloc(vec->data, new_cap * sizeof(*new_data));
    if (new_data == NULL) {
      return false;
    }
    vec->data = new_data;
    vec->cap = new_cap;
  }

  vec->data[vec->n++] = value;
  return true;
}

static int
trace_lat_uint32_cmp(const void *a, const void *b) {
  uint32_t va = *(const uint32_t *)a;
  uint32_t vb = *(const uint32_t *)b;

  return (va > vb) - (va < vb);
}

static uint32_t
trace_lat_quantile_ns(trace_lat_vec_st *vec, double q) {
  if (vec->n == 0) {
    return 0;
  }

  if (q <= 0.0) {
    return vec->data[0];
  }
  if (q >= 1.0) {
    return vec->data[vec->n - 1];
  }

  size_t idx = (size_t)((double)(vec->n - 1) * q);
  if (idx >= vec->n) {
    idx = vec->n - 1;
  }
  return vec->data[idx];
}

static void
trace_lat_merge_thread_samples(void) {
  pthread_mutex_lock(&trace_lat_agg_mtx);
  for (uint32_t kind = 0; kind < trace_lat_kind_invalid; kind++) {
    trace_lat_vec_st *src = &g_trace_lat_samples[kind];
    trace_lat_vec_st *dst = &trace_lat_agg[kind];

    if (src->n == 0) {
      continue;
    }

    if (dst->cap < dst->n + src->n) {
      size_t new_cap = dst->cap == 0 ? 4096u : dst->cap;
      while (new_cap < dst->n + src->n) {
        new_cap <<= 1;
      }
      uint32_t *new_data = cc_realloc(dst->data, new_cap * sizeof(*new_data));
      if (new_data == NULL) {
        log_warn("trace latency aggregate realloc failed for %s",
                 trace_lat_kind_names[kind]);
        continue;
      }
      dst->data = new_data;
      dst->cap = new_cap;
    }

    cc_memcpy(dst->data + dst->n, src->data, src->n * sizeof(*src->data));
    dst->n += src->n;
    cc_free(src->data);
    src->data = NULL;
    src->n = 0;
    src->cap = 0;
  }
  pthread_mutex_unlock(&trace_lat_agg_mtx);
}

static void
trace_lat_report_summary(void) {
  trace_lat_vec_st *get_vec = &trace_lat_agg[trace_lat_kind_get];
  trace_lat_vec_st *set_vec = &trace_lat_agg[trace_lat_kind_set];
  size_t total_n = get_vec->n + set_vec->n;
  if (total_n == 0) {
    return;
  }

  uint32_t *merged = cc_alloc(total_n * sizeof(*merged));
  if (merged == NULL) {
    log_warn("trace latency summary alloc failed");
    return;
  }

  if (get_vec->n > 0) {
    cc_memcpy(merged, get_vec->data, get_vec->n * sizeof(*merged));
  }
  if (set_vec->n > 0) {
    cc_memcpy(merged + get_vec->n, set_vec->data, set_vec->n * sizeof(*merged));
  }

  trace_lat_vec_st overall = {
      .data = merged,
      .n = total_n,
      .cap = total_n,
  };
  qsort(overall.data, overall.n, sizeof(*overall.data), trace_lat_uint32_cmp);

  uint32_t p50 = trace_lat_quantile_ns(&overall, 0.50);
  uint32_t p95 = trace_lat_quantile_ns(&overall, 0.95);
  uint32_t p99 = trace_lat_quantile_ns(&overall, 0.99);
  uint32_t pmax = overall.data[overall.n - 1];
  printf("sampled overall latency samples=%" PRIu64 " p50=%" PRIu32
         "ns p95=%" PRIu32 "ns p99=%" PRIu32 "ns max=%" PRIu32 "ns\n",
         (uint64_t)overall.n, p50, p95, p99, pmax);

  cc_free(merged);
}

static void
trace_lat_destroy_summary(void) {
  for (uint32_t kind = 0; kind < trace_lat_kind_invalid; kind++) {
    cc_free(trace_lat_agg[kind].data);
    trace_lat_agg[kind].data = NULL;
    trace_lat_agg[kind].n = 0;
    trace_lat_agg[kind].cap = 0;
  }
}

static void
trace_lat_flush_samples(void) {
  if (g_trace_lat_fp == NULL || g_trace_lat_buf_n == 0) {
    return;
  }

  for (uint32_t i = 0; i < g_trace_lat_buf_n; i++) {
    trace_lat_sample_st *s = &g_trace_lat_buf[i];
    fprintf(g_trace_lat_fp, "%" PRIu64 ",%s,%" PRIu32 "\n", s->sample_idx,
            trace_lat_kind_names[s->kind], s->latency_ns);
  }
  g_trace_lat_buf_n = 0;
}

static void
trace_lat_close_file(void) {
  if (g_trace_lat_fp == NULL) {
    trace_lat_merge_thread_samples();
    return;
  }

  trace_lat_flush_samples();
  fclose(g_trace_lat_fp);
  g_trace_lat_fp = NULL;
  trace_lat_merge_thread_samples();
}

static void
trace_lat_open_file(uint64_t thread_idx) {
  if (g_trace_lat_fp != NULL) {
    return;
  }

  char path[512];
  const char *prog = trace_prog_basename(trace_progname);
  int n = snprintf(path, sizeof(path), "%s.%s.lat.pid%d.t%02" PRIu64 ".csv",
                   prog, trace_lat_trace_name, (int)getpid(), thread_idx);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    log_warn("trace latency path truncated");
    return;
  }

  g_trace_lat_fp = fopen(path, "w");
  if (g_trace_lat_fp == NULL) {
    log_warn("failed to open trace latency csv %s: %s", path, strerror(errno));
    return;
  }

  setvbuf(g_trace_lat_fp, NULL, _IOFBF, 1 << 20);
  fprintf(g_trace_lat_fp, "sample_idx,kind,latency_ns\n");
}

static inline void
trace_lat_record(trace_lat_kind_e kind, uint64_t sample_idx,
                 uint64_t latency_ns) {
  if (kind >= trace_lat_kind_invalid) {
    return;
  }

  if (latency_ns > UINT32_MAX) {
    latency_ns = UINT32_MAX;
  }

  if (!trace_lat_vec_append(&g_trace_lat_samples[kind], (uint32_t)latency_ns)) {
    log_warn("trace latency sample buffer full for %s",
             trace_lat_kind_names[kind]);
  }

  if (g_trace_lat_fp == NULL) {
    return;
  }

  trace_lat_sample_st *s = &g_trace_lat_buf[g_trace_lat_buf_n++];
  s->sample_idx = sample_idx;
  s->kind = (uint8_t)kind;
  s->latency_ns = (uint32_t)latency_ns;
  if (g_trace_lat_buf_n >= TRACE_LAT_FLUSH_N) {
    trace_lat_flush_samples();
  }
}

static inline bool
trace_lat_should_sample(op_e op, uint64_t *sample_idx) {
  if (op != op_get && op != op_gets && op != op_set) {
    return false;
  }

  uint64_t seq = g_trace_lat_seq++;
  if ((seq & (TRACE_BOX_LATENCY_SAMPLE_STRIDE - 1ULL)) != 0) {
    return false;
  }

  if (sample_idx != NULL) {
    *sample_idx = seq;
  }
  return true;
}

static inline trace_lat_kind_e
trace_lat_kind_from_op(op_e op) {
  return (op == op_set) ? trace_lat_kind_set : trace_lat_kind_get;
}

static inline uint64_t
trace_mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void trace_box_hash_latency_record(uint8_t kind, uint64_t latency_ns);

void
trace_box_hash_latency_record(uint8_t kind, uint64_t latency_ns) {
  if (!g_trace_lat_active) {
    return;
  }
  if ((g_trace_lat_active_outer_kind == trace_lat_kind_get &&
       kind != trace_lat_kind_hash_get) ||
      (g_trace_lat_active_outer_kind == trace_lat_kind_set &&
       kind != trace_lat_kind_hash_set)) {
    return;
  }
  trace_lat_record((trace_lat_kind_e)kind, g_trace_lat_active_sample_idx,
                   latency_ns);
}

static inline rstatus_i
run_op_profiled(struct benchmark_entry *e) {
  uint64_t sample_idx = 0;
  if (!trace_lat_should_sample(e->op, &sample_idx)) {
    return run_op(e);
  }

  uint64_t t0 = trace_mono_ns();
  g_trace_lat_active_sample_idx = sample_idx;
  g_trace_lat_active = 1;
  g_trace_lat_active_outer_kind = trace_lat_kind_from_op(e->op);
  rstatus_i status = run_op(e);
  g_trace_lat_active = 0;
  g_trace_lat_active_outer_kind = trace_lat_kind_invalid;
  uint64_t t1 = trace_mono_ns();
  trace_lat_record(trace_lat_kind_from_op(e->op), sample_idx, t1 - t0);
  return status;
}
#else
static inline void
trace_lat_open_file(uint64_t thread_idx) {
  (void)thread_idx;
}

static inline void
trace_lat_flush_samples(void) {
}

static inline void
trace_lat_close_file(void) {
}

static inline rstatus_i
run_op_profiled(struct benchmark_entry *e) {
  return run_op(e);
}
#endif

#define BENCHMARK_OPTION(ACTION)                                           \
  ACTION(trace_path, OPTION_TYPE_STR, NULL, "path to the trace")           \
  ACTION(default_ttl_list, OPTION_TYPE_STR, "86400:1",                     \
         "a comma separated list of ttl:percent")                          \
  ACTION(n_thread, OPTION_TYPE_UINT, 1, "the number of threads")           \
  ACTION(debug_logging, OPTION_TYPE_BOOL, true, "turn on debug logging")   \
  ACTION(time_speedup, OPTION_TYPE_UINT, 1, "speed up the time in replay") \
  ACTION(max_trace_time_sec, OPTION_TYPE_UINT, 0,                          \
         "stop replay after this many trace seconds (0 disables)")         \
  ACTION(nottl, OPTION_TYPE_UINT, 0, "whether use trace TTL")

struct replay_specific {
  BENCHMARK_OPTION(OPTION_DECLARE)
};

struct benchmark_options {
  struct replay_specific benchmark;
  debug_options_st debug;
  struct option engine[]; /* storage-engine specific options... */
};
typedef struct benchmark_options bench_options_st;

static void
sync_engine_n_thread(struct benchmark *b, unsigned n_opts_all,
                     unsigned n_opts_storage, uint32_t nthread) {
  if (b == NULL || b->options == NULL || n_opts_storage == 0 ||
      n_opts_storage > n_opts_all) {
    return;
  }

  struct option *opts = (struct option *)b->options;
  unsigned opt_start = n_opts_all - n_opts_storage;
  char nthread_buf[32];
  int n = snprintf(nthread_buf, sizeof(nthread_buf), "%" PRIu32, nthread);
  if (n <= 0 || (size_t)n >= sizeof(nthread_buf)) {
    return;
  }

  for (unsigned i = opt_start; i < n_opts_all; i++) {
    if (cc_strcmp(opts[i].name, "n_thread") == 0 &&
        opts[i].type == OPTION_TYPE_UINT) {
      if (option_set(&opts[i], nthread_buf) != CC_OK) {
        log_warn("failed to sync engine n_thread=%" PRIu32, nthread);
      }
      return;
    }
  }
}

static rstatus_i benchmark_create(struct benchmark *b, const char *config) {
  cc_memset(val_array, 'A', MAX_VAL_LEN);
  for (int i = 0; i < MAX_VAL_LEN; i++) val_array[i] = (char)('A' + i % 26);

  unsigned n_opts_all, n_opts_bench, n_opts_dbg, n_opts_storage;
  struct replay_specific bench_opts = {BENCHMARK_OPTION(OPTION_INIT)};
  debug_options_st debug_opts = {DEBUG_OPTION(OPTION_INIT)};

  n_opts_bench = OPTION_CARDINALITY(struct replay_specific);
  n_opts_dbg = OPTION_CARDINALITY(debug_options_st);
  n_opts_storage = bench_storage_config_nopts();
  n_opts_all = n_opts_bench + n_opts_dbg + n_opts_storage;

  b->options = cc_alloc(sizeof(struct option) * n_opts_all);
  ASSERT(b->options != NULL);

  option_load_default((struct option *)&bench_opts, n_opts_bench);
  option_load_default((struct option *)&debug_opts, n_opts_dbg);

  BENCH_OPTS(b)->benchmark = bench_opts;
  BENCH_OPTS(b)->debug = debug_opts;
  bench_storage_config_init(BENCH_OPTS(b)->engine);

  if (config != NULL) {
    FILE *fp = fopen(config, "r");
    if (fp == NULL) {
      printf("cannot open config %s\n", config);
      exit(EX_CONFIG);
    }
    option_load_file(fp, (struct option *)b->options, n_opts_all);
    fclose(fp);
  }

  if (O_BOOL(b, debug_logging)) {
    if (debug_setup(&(BENCH_OPTS(b)->debug)) != CC_OK) {
      log_stderr("debug log setup failed");
      exit(EX_CONFIG);
    }
  }

  char *list_start = O_STR(b, default_ttl_list);
  char *curr = list_start;
  char *new_pos;
  delta_time_i ttl;
  double perc;
  int ttl_array_idx = 0;
  while (curr != NULL) {
    ttl = strtol(curr, &new_pos, 10);
    curr = new_pos;
    new_pos = strchr(curr, ':');
    ASSERT(new_pos != NULL);
    curr = new_pos + 1;
    perc = strtod(curr, &new_pos);
    for (int i = 0; i < (int)(perc * 100); i++) {
      default_ttls[ttl_array_idx + i] = ttl;
    }
    ttl_array_idx += (int)(perc * 100);
    printf("find TTL %" PRId32 ": perc %.4lf, ", ttl, perc);
    curr = new_pos;
    new_pos = strchr(curr, ',');
    curr = new_pos == NULL ? NULL : new_pos + 1;
  }
  printf("\n");

  if (ttl_array_idx != 100) {
    ASSERT(ttl_array_idx == 99);
    default_ttls[99] = default_ttls[98];
  }

  n_thread = O_UINT(b, n_thread);
  if (n_thread <= 0 || n_thread > N_MAX_THREAD) {
    log_stderr("invalid n_thread=%d (must be in [1,%d])\n", n_thread,
               N_MAX_THREAD);
    exit(EX_CONFIG);
  }
#if TRACE_BOX_LATENCY
  trace_lat_sanitize_label(trace_lat_trace_name, sizeof(trace_lat_trace_name),
                           trace_prog_basename(O_STR(b, trace_path)));
#endif
  sync_engine_n_thread(b, n_opts_all, n_opts_storage, (uint32_t)n_thread);
  time_speedup = O_UINT(b, time_speedup);
  max_trace_time_sec = O_UINT(b, max_trace_time_sec);
  int nottl = O_UINT(b, nottl);

  for (int i = 0; i < n_thread; i++) {
    readers[i] = open_trace(O_STR(b, trace_path), default_ttls, nottl);
    if (readers[i] == NULL) {
      printf("failed to open trace %s\n", O_STR(b, trace_path));
      exit(EX_CONFIG);
    }

    if (n_thread > 1) {
      size_t entry_size = readers[i]->trace_entry_size;
      readers[i]->offset = (size_t)i * entry_size;
      readers[i]->offset_step = (size_t)n_thread * entry_size;
    } else {
      readers[i]->offset = 0;
      readers[i]->offset_step = readers[i]->trace_entry_size;
    }
    readers[i]->reader_id = 0;
  }

  return CC_OK;
}

static void benchmark_destroy(struct benchmark *b) {
  cc_free(b->options);
  for (int i = 0; i < n_thread; i++) {
    close_trace(readers[i]);
  }
}

static struct duration trace_replay_run(void) {
  struct reader *reader = readers[0];
  reader->update_time = false;
  struct benchmark_entry *e = reader->e;

  struct duration d, d1;
  duration_start(&d);

  rstatus_i status;

  trace_lat_open_file(0);

  read_trace(reader);
  e->op = op_set;
  run_op_profiled(e);
  e->op = op_get;
  run_op_profiled(e);
  e->op = op_delete;
  run_op_profiled(e);
  e->op = op_get;
  run_op_profiled(e);

  int32_t last_print = 0;
  while (read_trace(reader) == 0) {
    if (max_trace_time_sec > 0 &&
        (uint32_t)reader->curr_ts > max_trace_time_sec) {
      break;
    }
    proc_sec = reader->curr_ts * time_speedup;
    if (time_proc_sec() % 21600 == 0 && time_proc_sec() != last_print) {
      last_print = time_proc_sec();
      duration_snapshot(&d1, &d);
      duration_stop(&d1);
      double ds = duration_sec(&d1);
      printf(
          "%.2lf hour, run %.2lf sec, throughput %.2lf MQPS, %ld %ld requests, "
          "miss ratio %.4lf\n",
          (double)time_proc_sec() / 3600.0, ds, (double)n_req / 1000000.0 / ds,
          n_req, n_get_req, (double)n_miss / (double)n_get_req);
    }

    status = run_op_profiled(e);
    op_cnt[e->op] += 1;
#if TRACE_SET_FAIL_STATS
    if (e->op == op_set) {
      n_set_req += 1;
      if (status != CC_OK) {
        n_set_fail += 1;
      }
    }
#endif

    if (e->op == op_get) {
      n_get_req += 1;

      if (status == CC_EEMPTY) {
        n_miss += 1;
        op_cnt[op_set] += 1;
        e->op = op_set;
        status = run_op_profiled(e);
#if TRACE_SET_FAIL_STATS
        n_set_req += 1;
        if (status != CC_OK) {
          n_set_fail += 1;
        }
#endif
        n_req += 1;
      }
    }

    n_req += 1;
  }

  duration_stop(&d);
  trace_lat_close_file();

  return d;
}

static void *_time_update_thread(void *arg) {
#ifdef __APPLE__
  pthread_setname_np("time");
#else
  pthread_setname_np(pthread_self(), "time");
#endif

  time_t wall_clock = time(NULL);
  proc_sec = 0;
  bool stop_local = __atomic_load_n(&stop, __ATOMIC_RELAXED);
  while (!stop_local) {
    int32_t min_ts = readers[0]->curr_ts;
    for (int i = 0; i < n_thread; i++) {
      if (readers[i]->curr_ts < min_ts) {
        min_ts = readers[i]->curr_ts;
      }
    }
    if (proc_sec < min_ts) {
      __atomic_store_n(&proc_sec, min_ts, __ATOMIC_RELAXED);
      if (min_ts % 3600 == 0) {
        printf(
            "clock time %ld, trace time %d, %ld req, throughput %.2lf MQPS\n",
            time(NULL) - wall_clock, min_ts, n_req,
            (double)n_req / 1000000.0 / (time(NULL) - wall_clock));
      }
    }
    proc_sec = min_ts;
    usleep(2000);
    stop_local = __atomic_load_n(&stop, __ATOMIC_RELAXED);
  }

  printf("end time %d\n", proc_sec);
  return NULL;
}

static void *_trace_replay_thread(void *arg) {
  static __thread uint64_t local_n_miss = 0;
  static __thread uint64_t local_n_get_req = 0;
  static __thread uint64_t local_n_req = 0;
#if TRACE_SET_FAIL_STATS
  static __thread uint64_t local_n_set_req = 0;
  static __thread uint64_t local_n_set_fail = 0;
#endif
  static __thread uint64_t local_op_cnt[op_invalid] = {0};

  uint64_t idx = (uint64_t)arg;

  char thread_name[16];
  snprintf(thread_name, 16, "replay_%lu", (unsigned long)idx);

#ifdef __APPLE__
  pthread_setname_np(thread_name);
#else
  pthread_setname_np(pthread_self(), thread_name);
#endif

  struct reader *reader = readers[idx];
  struct benchmark_entry *e = reader->e;

  rstatus_i status;

  trace_lat_open_file(idx);

  while (!start) {
    ;
  }

  while (true) {
    if (__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
      break;
    }
    if (read_trace(reader) != 0) {
      break;
    }
    if (max_trace_time_sec > 0 &&
        (uint32_t)reader->curr_ts > max_trace_time_sec) {
      __atomic_store_n(&stop, true, __ATOMIC_RELAXED);
      break;
    }

    if (e->op == op_incr || e->op == op_decr || e->op == op_add ||
        e->op == op_replace || e->op == op_cas) {
      e->op = op_set;
    }

    status = run_op_profiled(e);
    local_op_cnt[e->op] += 1;
#if TRACE_SET_FAIL_STATS
    if (e->op == op_set) {
      local_n_set_req += 1;
      if (status != CC_OK) {
        local_n_set_fail += 1;
      }
    }
#endif

    if (e->op == op_get) {
      local_n_get_req += 1;

      if (status == CC_EEMPTY) {
        local_n_miss += 1;

        if (e->val_len != 0) {
          local_op_cnt[op_set] += 1;
          e->op = op_set;
          status = run_op_profiled(e);
#if TRACE_SET_FAIL_STATS
          local_n_set_req += 1;
          if (status != CC_OK) {
            local_n_set_fail += 1;
          }
#endif
          local_n_req += 1;
        }
      }
    }

    local_n_req += 1;
    if (local_n_req % 1000000 == 0) {
      __atomic_add_fetch(&n_req, local_n_req, __ATOMIC_RELAXED);
      __atomic_add_fetch(&n_get_req, local_n_get_req, __ATOMIC_RELAXED);
      __atomic_add_fetch(&n_miss, local_n_miss, __ATOMIC_RELAXED);
#if TRACE_SET_FAIL_STATS
      __atomic_add_fetch(&n_set_req, local_n_set_req, __ATOMIC_RELAXED);
      __atomic_add_fetch(&n_set_fail, local_n_set_fail, __ATOMIC_RELAXED);
#endif
      local_n_req = 0;
      local_n_get_req = 0;
      local_n_miss = 0;
#if TRACE_SET_FAIL_STATS
      local_n_set_req = 0;
      local_n_set_fail = 0;
#endif
    }
  }

  __atomic_add_fetch(&n_req, local_n_req, __ATOMIC_RELAXED);
  __atomic_add_fetch(&n_get_req, local_n_get_req, __ATOMIC_RELAXED);
  __atomic_add_fetch(&n_miss, local_n_miss, __ATOMIC_RELAXED);
#if TRACE_SET_FAIL_STATS
  __atomic_add_fetch(&n_set_req, local_n_set_req, __ATOMIC_RELAXED);
  __atomic_add_fetch(&n_set_fail, local_n_set_fail, __ATOMIC_RELAXED);
#endif
  for (int i = 0; i < op_invalid; i++) {
    __atomic_add_fetch(&op_cnt[i], local_op_cnt[i], __ATOMIC_RELAXED);
  }

  trace_lat_close_file();

  return NULL;
}

static struct duration trace_replay_run_mt(struct benchmark *b) {
  pthread_t time_update_tid;
  pthread_t pids[N_MAX_THREAD];
  start = false;
  stop = false;

  pthread_create(&time_update_tid, NULL, _time_update_thread, NULL);

  for (int i = 0; i < n_thread; i++) {
    readers[i]->update_time = false;
    pthread_create(&pids[i], NULL, _trace_replay_thread,
                   (void *)(unsigned long)i);
  }

  /* wait for eval thread ready */
  sleep(1);
  start = true;

  struct duration d;
  duration_start(&d);

  for (int i = 0; i < n_thread; i++) {
    pthread_join(pids[i], NULL);
  }
  duration_stop(&d);

  stop = true;
  pthread_join(time_update_tid, NULL);

  return d;
}

int main(int argc, char *argv[]) {
#ifdef __APPLE__
  pthread_setname_np("main");
#else
  pthread_setname_np(pthread_self(), "main");
#endif

  struct benchmark b;
  struct duration d;
  trace_progname = argc > 0 ? argv[0] : NULL;
  if (benchmark_create(&b, argv[1]) != 0) {
    loga("failed to create benchmark instance");
    return -1;
  }

  bench_storage_init(BENCH_OPTS(&b)->engine, 0, 0);

  if (n_thread == 1) {
    d = trace_replay_run();
  } else {
    d = trace_replay_run_mt(&b);
  }

  printf("%s total benchmark runtime: %.2lf s, throughput %.2lf M QPS\n",
         argv[1], duration_sec(&d), n_req / duration_sec(&d) / 1000000);
  printf("average operation latency: %.2lf ns, miss ratio %.4lf\n",
         duration_ns(&d) / n_req, (double)n_miss / n_get_req);
  printf("Number of requests: %" PRIu64 ", Number of miss: %" PRIu64
         " Throughput without miss requests: %.2lf M QPS\n",
         n_req, n_miss,
         (double)(n_req - n_miss * 2) / duration_sec(&d) / 1000000);
#if TRACE_BOX_LATENCY
  printf("sampled overall latency summary (aggregate over all threads)\n");
  trace_lat_report_summary();
#endif
#if TRACE_SET_FAIL_STATS
  double set_fail_ratio = 0.0;
  if (n_set_req > 0) {
    set_fail_ratio = (double)n_set_fail / (double)n_set_req;
  }
  printf("set failure ratio: %.6lf (%" PRIu64 "/%" PRIu64 ")\n",
         set_fail_ratio, n_set_fail, n_set_req);
#endif

  for (op_e op = op_get; op < op_invalid; op++) {
    if (op_cnt[op] == 0) continue;
    printf("op %16s %16" PRIu64 "(%.4lf)\n", op_names[op], op_cnt[op],
           (double)op_cnt[op] / n_req);
  }

  benchmark_destroy(&b);
  bench_storage_deinit();
  if (mlog_debug_emit_gc_summary != NULL) {
    mlog_debug_emit_gc_summary();
  }
  if (item_debug_emit_bottleneck_summary != NULL) {
    item_debug_emit_bottleneck_summary();
  }
#if TRACE_BOX_LATENCY
  trace_lat_destroy_summary();
#endif

  return 0;
}
