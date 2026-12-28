#include "background.h"
#include "learnedindex.h"
#include "mlog.h"

#include "cc_debug.h"
#include "cc_option.h"
#include "cc_mm.h"

#include <pthread.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>

extern volatile bool stop;
extern pthread_t bg_tid;
extern mlog_options_st *mlog_options;
extern mlog_heapinfo_st heap;

static pthread_t gc_tid;
static pthread_mutex_t gc_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc_cv = PTHREAD_COND_INITIALIZER;

static int32_t *gc_next;
static int32_t *gc_prev;
static bool *gc_in_queue;
static bool *gc_pending_front;
static proc_time_i *gc_last_front_at;
static proc_time_i *gc_last_busy_requeue_at;
static proc_time_fine_i *gc_last_pred_probe_at_us;
static uint64_t *gc_last_pred_probe_front_req;
static proc_time_fine_i *gc_last_full_fit_check_at_us;
static proc_time_fine_i *gc_last_tail_enq_at_us;
static __thread proc_time_fine_i gc_tail_now_cached_us;
static __thread uint32_t gc_tail_now_cached_ctr;
static int32_t gc_head = -1;
static int32_t gc_tail = -1;
static bool gc_batch_active = false;
static bool gc_front_lock = false;
static uint32_t gc_queue_len_cur = 0;
static uint32_t gc_queue_len_peak = 0;

static int32_t gc_last_done_log = -1;
static uint32_t gc_same_log_streak = 0;
static proc_time_i gc_last_front_issue = 0;

static uint64_t gc_sched_tail_enq = 0;
static uint64_t gc_sched_tail_dup = 0;
static uint64_t gc_front_req = 0;
static uint64_t gc_front_enq = 0;
static uint64_t gc_front_demote_global = 0;
static uint64_t gc_front_demote_log = 0;
static uint64_t gc_front_demote_streak = 0;
static uint64_t gc_front_pending = 0;
static uint64_t gc_skip_not_accessible = 0;
static uint64_t gc_skip_min_interval = 0;
static uint64_t gc_skip_no_benefit = 0;
static uint64_t gc_skip_low_dead = 0;
static uint64_t gc_skip_pred_abort = 0;
static uint64_t gc_skip_busy = 0;
static uint64_t gc_skip_busy_w_ref = 0;
static uint64_t gc_skip_busy_r_ref = 0;
static uint64_t gc_skip_busy_gc_in_progress = 0;
static uint64_t gc_skip_busy_requeue = 0;
static uint64_t gc_skip_busy_drop = 0;
static uint64_t gc_exec_runs = 0;
static uint64_t gc_pred_abort_shrink_try = 0;
static uint64_t gc_pred_abort_shrink_succ = 0;
static uint64_t gc_pred_abort_relieve_skip = 0;
static uint64_t gc_pred_abort_relieve_no_candidate = 0;
static uint64_t gc_pred_abort_probe_allow = 0;
static uint64_t gc_pred_abort_probe_deny = 0;
static uint64_t gc_pred_abort_full_check = 0;
static uint64_t gc_pred_abort_full_fit = 0;
static proc_time_fine_i gc_last_pred_abort_shrink_at_us = 0;
static proc_time_fine_i gc_last_pred_abort_relieve_fail_at_us = 0;
static proc_time_fine_i gc_last_pred_abort_front_try_at_us = 0;

#ifndef MLOG_GC_SCHED_STATS
#define MLOG_GC_SCHED_STATS 0
#endif

#ifndef MLOG_GC_BOTTLENECK_OBSERVE
#define MLOG_GC_BOTTLENECK_OBSERVE 0
#endif

typedef struct {
    uint64_t tail_enq;
    uint64_t tail_dup;
    uint64_t front_req;
    uint64_t front_enq;
    uint64_t front_pending;
    uint64_t skip_not_accessible;
    uint64_t skip_min_interval;
    uint64_t skip_no_benefit;
    uint64_t skip_low_dead;
    uint64_t skip_pred_abort;
    uint64_t skip_busy;
    uint64_t skip_busy_requeue;
    uint64_t skip_busy_drop;
} gc_log_sched_stats_t;

static gc_log_sched_stats_t *gc_log_stats = NULL;

#if MLOG_GC_SCHED_STATS
#define GC_DIAG_ADD(_field)                                                  \
    __atomic_add_fetch(&(_field), 1, __ATOMIC_RELAXED)
#define GC_LOG_STAT_INC(_log_id, _field)                                    \
    do {                                                                     \
        if (gc_log_stats != NULL && (_log_id) < heap.n_log) {               \
            __atomic_add_fetch(&gc_log_stats[(_log_id)]._field, 1,          \
                               __ATOMIC_RELAXED);                            \
        }                                                                    \
    } while (0)
#else
#define GC_DIAG_ADD(_field)                                                  \
    do {                                                                     \
        (void)sizeof(_field);                                                \
    } while (0)
#define GC_LOG_STAT_INC(_log_id, _field)                                    \
    do {                                                                     \
        (void)(_log_id);                                                     \
    } while (0)
#endif

static void
_gc_emit_bottleneck_summary(void)
{
#if MLOG_GC_BOTTLENECK_OBSERVE
    fprintf(stderr,
        "[mlog-gc-bottleneck] qpeak=%" PRIu32
        " runs=%" PRIu64
        " tail_enq=%" PRIu64
        " tail_dup=%" PRIu64
        " front_req=%" PRIu64
        " front_enq=%" PRIu64
        " front_pending=%" PRIu64
        " skip_minint=%" PRIu64
        " skip_nb=%" PRIu64
        " skip_low_dead=%" PRIu64
        " skip_pred_abort=%" PRIu64
        " skip_busy=%" PRIu64
        " busy_requeue=%" PRIu64
        " busy_drop=%" PRIu64
        " pred_shrink_try=%" PRIu64
        " pred_shrink_succ=%" PRIu64
        " pred_relieve_skip=%" PRIu64
        " pred_relieve_nocand=%" PRIu64
        " pred_full_chk=%" PRIu64
        " pred_full_fit=%" PRIu64
        " pred_probe_allow=%" PRIu64
        " pred_probe_deny=%" PRIu64
        " last_done=%" PRIi32
        " streak=%" PRIu32 "\n",
        gc_queue_len_peak,
        __atomic_load_n(&gc_exec_runs, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_sched_tail_enq, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_sched_tail_dup, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_req, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_enq, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_pending, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_min_interval, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_no_benefit, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_low_dead, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_pred_abort, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_requeue, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_drop, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_shrink_try, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_shrink_succ, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_relieve_skip, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_relieve_no_candidate, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_full_check, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_full_fit, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_probe_allow, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_probe_deny, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_last_done_log, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_same_log_streak, __ATOMIC_RELAXED));
#endif
}

#define LI_INTERVAL_MAX 3600u
#define LI_BACKOFF_DUR_US 200000u
#define GC_PRED_ABORT_SHRINK_MIN_INTERVAL_US 200000LL
#define GC_PRED_ABORT_SHRINK_MIN_SLACK (512 * KiB)
#define GC_PRED_ABORT_SHRINK_STRICT_MIN_SLACK (2 * MiB)
#define GC_PRED_ABORT_SHRINK_MAX_UTIL_PCT 90u
#define GC_PRED_ABORT_SHRINK_STRICT_MAX_UTIL_PCT 80u
#define GC_PRED_ABORT_SHRINK_MAX_TRIES 12u
#define GC_PRED_ABORT_SHRINK_FAIL_COOLDOWN_US 500000LL
#define GC_PRED_ABORT_SHRINK_FRONT_MIN_INTERVAL_US 200000LL
#define GC_PRED_ABORT_PROBE_MIN_INTERVAL_US 200000LL
#define GC_PRED_ABORT_PROBE_FRONT_REQ_DELTA 32u
#define GC_PRED_ABORT_FULL_CHECK_MIN_INTERVAL_US 500000LL
#define GC_PRED_ABORT_RETRY_MIN_INTERVAL 1
#define GC_PRED_ABORT_RETRY_MID_INTERVAL 4
#define GC_PRED_ABORT_RETRY_LARGE_INTERVAL 4
#define GC_TAIL_ENQ_MIN_INTERVAL_US 1000LL
#define GC_TAIL_NOW_CACHE_REFRESH_MASK 0x1Fu
#define GC_BATCH_YIELD_DEFAULT_US 200u
#define GC_BATCH_YIELD_PRESSURE_US 20u
#define GC_BATCH_BACKLOG_HIGH_WATERMARK 4u
#define GC_BATCH_BACKLOG_SEVERE_WATERMARK 16u

static void _gc_queue_unlink(uint32_t log_id);
static void _gc_queue_push_head(uint32_t log_id);
static bool _gc_reclaim_too_small(uint32_t log_id, bool low_space);

static uint32_t
_gc_queue_len_locked(void)
{
    uint32_t cnt = 0;
    int32_t cur = gc_head;
    while (cur >= 0) {
        cnt++;
        cur = gc_next[cur];
    }
    return cnt;
}

static bool
_gc_disabled(void)
{
    return mlog_effective_no_gc_fast();
}

static uint32_t
_gc_emergency_min_interval(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(&mlog_options->mlog_gc_emergency_min_interval);
    }
    return LOG_GC_EMERGENCY_MIN_INTERVAL;
}

static uint32_t
_gc_no_benefit_interval(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(&mlog_options->mlog_gc_no_benefit_interval);
    }
    return LOG_GC_NO_BENEFIT_INTERVAL;
}

static uint32_t
_gc_no_benefit_deleted_threshold(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(
            &mlog_options->mlog_gc_nb_deleted_threshold);
    }
    return LOG_GC_NO_BENEFIT_DELETED_THRESHOLD;
}

static uint32_t
_gc_round_max_logs(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(&mlog_options->mlog_gc_round_max_logs);
    }
    return LOG_GC_ROUND_MAX_LOGS;
}

static uint32_t
_gc_round_max_seconds(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(&mlog_options->mlog_gc_round_max_seconds);
    }
    return LOG_GC_ROUND_MAX_SECONDS;
}

static uint32_t
_gc_profile_interval(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(&mlog_options->mlog_gc_profile_interval);
    }
    return LOG_GC_PROFILE_INTERVAL;
}

static proc_time_i
_gc_min_interval_for_log(uint32_t log_id, bool low_space)
{
    proc_time_i min_interval = LOG_GC_MIN_INTERVAL;
    if (low_space) {
        return min_interval;
    }

    size_t cap = mlog_log_capacity(log_id);
    bool single_front = false;
    if (mlog_options != NULL) {
        single_front = option_uint(&mlog_options->n_thread) <= 1u;
    }
    if (single_front && heap.heap_size >= (size_t)(32ULL << 30)) {
        if (cap >= (size_t)(1024ULL * MiB) && min_interval < 16) {
            return 16;
        }
        if (cap >= (size_t)(512ULL * MiB) && min_interval < 12) {
            return 12;
        }
    }
    if (cap >= (512 * MiB) && min_interval < 8) {
        return 8;
    }
    if (cap >= (128 * MiB) && min_interval < 5) {
        return 5;
    }
    return min_interval;
}

static uint32_t
_gc_diag_interval(void)
{
    return 0;
}

static proc_time_i
_gc_pred_abort_retry_interval(uint32_t log_id)
{
    size_t cap = mlog_log_capacity(log_id);
    if (cap >= (size_t)(1024 * MiB)) {
        return (proc_time_i)GC_PRED_ABORT_RETRY_LARGE_INTERVAL;
    }
    if (cap >= (size_t)(256 * MiB)) {
        return (proc_time_i)GC_PRED_ABORT_RETRY_MID_INTERVAL;
    }
    return (proc_time_i)GC_PRED_ABORT_RETRY_MIN_INTERVAL;
}

static inline void
_gc_note_pred_abort_cooldown(struct mlog *log, proc_time_i now,
                             proc_time_i retry_interval)
{
    proc_time_i last_no_benefit =
        __atomic_load_n(&log->last_no_benefit_gc_at, __ATOMIC_RELAXED);
    if (last_no_benefit == 0 ||
        (now - last_no_benefit) >= retry_interval) {
        __atomic_store_n(&log->last_no_benefit_gc_at, now, __ATOMIC_RELAXED);
    }
}

static uint32_t
_li_run_interval(void)
{
    if (mlog_options != NULL) {
        return (uint32_t)option_uint(&mlog_options->mlog_li_run_interval);
    }
    return LOG_LI_RUN_INTERVAL;
}

static inline proc_time_fine_i
_gc_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (proc_time_fine_i)ts.tv_sec * 1000000LL +
           (proc_time_fine_i)(ts.tv_nsec / 1000);
}

static inline proc_time_fine_i
_gc_tail_now_us_cached(void)
{
    if (gc_tail_now_cached_us == 0 ||
        (gc_tail_now_cached_ctr++ & GC_TAIL_NOW_CACHE_REFRESH_MASK) == 0u) {
        gc_tail_now_cached_us = _gc_mono_us();
    }
    return gc_tail_now_cached_us;
}

static void
_gc_log_diag(proc_time_i now)
{
    uint32_t qlen = 0;
    pthread_mutex_lock(&gc_mtx);
    qlen = _gc_queue_len_locked();
    pthread_mutex_unlock(&gc_mtx);

    log_info(
        "mlog gc diag now=%" PRIi32
        " qlen=%" PRIu32
        " runs=%" PRIu64
        " tail_enq=%" PRIu64
        " tail_dup=%" PRIu64
        " front_req=%" PRIu64
        " front_enq=%" PRIu64
        " front_pending=%" PRIu64
        " front_demote_g=%" PRIu64
        " front_demote_l=%" PRIu64
        " front_demote_s=%" PRIu64
        " skip_inacc=%" PRIu64
        " skip_minint=%" PRIu64
        " skip_nb=%" PRIu64
        " skip_low_dead=%" PRIu64
        " skip_pred_abort=%" PRIu64
        " skip_busy=%" PRIu64
        " skip_busy_w=%" PRIu64
        " skip_busy_r=%" PRIu64
        " skip_busy_gc=%" PRIu64
        " busy_requeue=%" PRIu64
        " busy_drop=%" PRIu64
        " pred_shrink_try=%" PRIu64
        " pred_shrink_succ=%" PRIu64
        " pred_relieve_skip=%" PRIu64
        " pred_relieve_nocand=%" PRIu64
        " pred_full_chk=%" PRIu64
        " pred_full_fit=%" PRIu64
        " pred_probe_allow=%" PRIu64
        " pred_probe_deny=%" PRIu64
        " last_done=%" PRIi32
        " streak=%" PRIu32,
        now,
        qlen,
        __atomic_load_n(&gc_exec_runs, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_sched_tail_enq, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_sched_tail_dup, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_req, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_enq, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_pending, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_demote_global, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_demote_log, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_front_demote_streak, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_not_accessible, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_min_interval, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_no_benefit, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_low_dead, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_pred_abort, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_w_ref, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_r_ref, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_gc_in_progress, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_requeue, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_skip_busy_drop, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_shrink_try, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_shrink_succ, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_relieve_skip, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_relieve_no_candidate, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_full_check, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_full_fit, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_probe_allow, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_pred_abort_probe_deny, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_last_done_log, __ATOMIC_RELAXED),
        __atomic_load_n(&gc_same_log_streak, __ATOMIC_RELAXED));
}

static void
_gc_queue_init(void)
{
    if (gc_next != NULL) {
        return;
    }

    gc_next = cc_alloc(sizeof(int32_t) * heap.n_log);
    gc_prev = cc_alloc(sizeof(int32_t) * heap.n_log);
    gc_in_queue = cc_alloc(sizeof(bool) * heap.n_log);
    gc_pending_front = cc_alloc(sizeof(bool) * heap.n_log);
    gc_last_front_at = cc_alloc(sizeof(proc_time_i) * heap.n_log);
    gc_last_busy_requeue_at = cc_alloc(sizeof(proc_time_i) * heap.n_log);
    gc_last_pred_probe_at_us = cc_alloc(sizeof(proc_time_fine_i) * heap.n_log);
    gc_last_pred_probe_front_req = cc_alloc(sizeof(uint64_t) * heap.n_log);
    gc_last_full_fit_check_at_us =
        cc_alloc(sizeof(proc_time_fine_i) * heap.n_log);
    gc_last_tail_enq_at_us =
        cc_alloc(sizeof(proc_time_fine_i) * heap.n_log);
#if MLOG_GC_SCHED_STATS
    gc_log_stats = cc_calloc(heap.n_log, sizeof(*gc_log_stats));
#else
    gc_log_stats = NULL;
#endif
    if (gc_next == NULL || gc_prev == NULL || gc_in_queue == NULL ||
        gc_pending_front == NULL || gc_last_front_at == NULL ||
        gc_last_busy_requeue_at == NULL || gc_last_pred_probe_at_us == NULL ||
        gc_last_pred_probe_front_req == NULL ||
        gc_last_full_fit_check_at_us == NULL ||
        gc_last_tail_enq_at_us == NULL ||
#if MLOG_GC_SCHED_STATS
        gc_log_stats == NULL
#else
        false
#endif
        ) {
        log_crit("failed to allocate gc queue metadata");
        exit(EX_OSERR);
    }

    for (uint32_t i = 0; i < heap.n_log; i++) {
        gc_next[i] = -1;
        gc_prev[i] = -1;
        gc_in_queue[i] = false;
        gc_pending_front[i] = false;
        gc_last_front_at[i] = 0;
        gc_last_busy_requeue_at[i] = 0;
        gc_last_pred_probe_at_us[i] = 0;
        gc_last_pred_probe_front_req[i] = 0;
        gc_last_full_fit_check_at_us[i] = 0;
        gc_last_tail_enq_at_us[i] = 0;
    }

    __atomic_store_n(&gc_last_done_log, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_same_log_streak, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_last_front_issue, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_sched_tail_enq, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_sched_tail_dup, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_front_req, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_front_enq, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_front_demote_global, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_front_demote_log, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_front_demote_streak, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_front_pending, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_not_accessible, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_min_interval, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_no_benefit, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_low_dead, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_pred_abort, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_busy, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_busy_w_ref, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_busy_r_ref, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_busy_gc_in_progress, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_busy_requeue, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_skip_busy_drop, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_exec_runs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_shrink_try, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_shrink_succ, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_relieve_skip, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_relieve_no_candidate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_full_check, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_full_fit, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_probe_allow, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_pred_abort_probe_deny, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_last_pred_abort_shrink_at_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_last_pred_abort_relieve_fail_at_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&gc_last_pred_abort_front_try_at_us, 0, __ATOMIC_RELAXED);
    gc_queue_len_cur = 0;
    gc_queue_len_peak = 0;
}

static bool
_gc_low_space(uint32_t log_id)
{
    size_t cap = mlog_log_capacity(log_id);
    if (cap == 0) {
        return false;
    }
    size_t write_offset = heap.mlogs[log_id].write_offset;
    size_t remaining = (write_offset >= cap) ? 0 : (cap - write_offset);
    size_t threshold = LOG_GC_BYPASS_REMAINING_MIN;
    size_t ratio_threshold = cap / LOG_GC_BYPASS_REMAINING_RATIO;
    if (ratio_threshold > threshold) {
        threshold = ratio_threshold;
    }
    return remaining <= threshold;
}

static uint32_t
_gc_low_space_log_count(void)
{
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < heap.n_log; i++) {
        if (heap.mlogs[i].accessible == 0) {
            continue;
        }
        if (_gc_low_space(i)) {
            if (_gc_reclaim_too_small(i, true)) {
                continue;
            }
            cnt++;
        }
    }
    return cnt;
}

static bool
_gc_reclaim_too_small(uint32_t log_id, bool low_space)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    size_t cap = mlog_log_capacity(log_id);
    if (cap == 0) {
        return true;
    }
    uint32_t write_offset =
        __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    if (write_offset == 0) {
        return true;
    }

    uint32_t live_bytes =
        __atomic_load_n(&log->live_bytes, __ATOMIC_RELAXED);
    uint32_t reclaimable = (write_offset > live_bytes) ?
        (write_offset - live_bytes) : 0;

    /*
     * Under low-space pressure, tiny/very-dense logs often trigger frequent
     * front-GC that cannot free meaningful space. Skip these rounds early.
     */
    if (low_space) {
        if (cap <= (2 * MiB) && reclaimable <= (64 * KiB)) {
            return true;
        }
        uint32_t sparse_pct_threshold = 3u;
        if (heap.heap_size <= (size_t)(1ULL * GiB)) {
            sparse_pct_threshold = 1u;
        } else if (heap.heap_size <= (size_t)(6ULL * GiB)) {
            sparse_pct_threshold = 2u;
        }
        if (cap <= (8 * MiB) &&
            ((uint64_t)reclaimable * 100ULL) <=
                ((uint64_t)write_offset * (uint64_t)sparse_pct_threshold)) {
            return true;
        }
    }

    /*
     * Skip tiny-gain GC rounds to avoid spending GC budget on logs that are
     * almost fully live and not under immediate space pressure.
     */
    if (write_offset <= (512 * KiB) && reclaimable <= (96 * KiB)) {
        return true;
    }
    if (write_offset <= (2 * MiB) && reclaimable <= (160 * KiB)) {
        return true;
    }

    return false;
}

static bool
_gc_allow_pred_abort_probe(uint32_t log_id, bool from_front)
{
    if (log_id >= heap.n_log || gc_last_pred_probe_at_us == NULL) {
        return false;
    }

    if (!from_front) {
        GC_DIAG_ADD(gc_pred_abort_probe_deny);
        return false;
    }

    proc_time_fine_i now_us = _gc_mono_us();
    proc_time_fine_i last_us =
        __atomic_load_n(&gc_last_pred_probe_at_us[log_id], __ATOMIC_RELAXED);
    if (last_us != 0 &&
        (now_us - last_us) < GC_PRED_ABORT_PROBE_MIN_INTERVAL_US) {
        GC_DIAG_ADD(gc_pred_abort_probe_deny);
        return false;
    }

    if (from_front && gc_last_pred_probe_front_req != NULL) {
        /*
         * Probe gating must work even when per-log GC sched stats are disabled.
         * Fall back to global front request counter in that case.
         */
        uint64_t front_req_now =
            __atomic_load_n(&gc_front_req, __ATOMIC_RELAXED);
        if (gc_log_stats != NULL) {
            front_req_now =
                __atomic_load_n(&gc_log_stats[log_id].front_req, __ATOMIC_RELAXED);
        }
        uint64_t last_req =
            __atomic_load_n(&gc_last_pred_probe_front_req[log_id], __ATOMIC_RELAXED);
        uint64_t delta = (front_req_now >= last_req) ? (front_req_now - last_req) : 0;
        if (delta < GC_PRED_ABORT_PROBE_FRONT_REQ_DELTA) {
            GC_DIAG_ADD(gc_pred_abort_probe_deny);
            return false;
        }
        __atomic_store_n(&gc_last_pred_probe_front_req[log_id], front_req_now,
                         __ATOMIC_RELAXED);
    }

    __atomic_store_n(&gc_last_pred_probe_at_us[log_id], now_us, __ATOMIC_RELAXED);
    GC_DIAG_ADD(gc_pred_abort_probe_allow);
    return true;
}

static bool
_gc_try_pred_abort_full_can_fit(uint32_t log_id, bool low_space)
{
    if (!low_space || log_id >= heap.n_log || gc_last_full_fit_check_at_us == NULL) {
        return false;
    }

    proc_time_fine_i now_us = _gc_mono_us();
    proc_time_fine_i last_us = __atomic_load_n(&gc_last_full_fit_check_at_us[log_id],
                                                __ATOMIC_RELAXED);
    if (last_us != 0 &&
        (now_us - last_us) < GC_PRED_ABORT_FULL_CHECK_MIN_INTERVAL_US) {
        return false;
    }

    __atomic_store_n(&gc_last_full_fit_check_at_us[log_id], now_us, __ATOMIC_RELAXED);
    GC_DIAG_ADD(gc_pred_abort_full_check);
    if (mlog_gc_backup_can_fit(log_id)) {
        GC_DIAG_ADD(gc_pred_abort_full_fit);
        return true;
    }
    return false;
}

static bool
_gc_try_relieve_pred_abort_pressure(uint32_t avoid_log_id, bool from_front,
    bool low_space)
{
    proc_time_fine_i now_us = _gc_mono_us();
    if (!low_space) {
        return false;
    }
    if (from_front) {
        proc_time_fine_i last_front_try =
            __atomic_load_n(&gc_last_pred_abort_front_try_at_us, __ATOMIC_RELAXED);
        if (last_front_try != 0 &&
            (now_us - last_front_try) < GC_PRED_ABORT_SHRINK_FRONT_MIN_INTERVAL_US) {
            GC_DIAG_ADD(gc_pred_abort_relieve_skip);
            return false;
        }
        __atomic_store_n(&gc_last_pred_abort_front_try_at_us, now_us,
                         __ATOMIC_RELAXED);
    }

    proc_time_fine_i last_fail =
        __atomic_load_n(&gc_last_pred_abort_relieve_fail_at_us, __ATOMIC_RELAXED);
    if (last_fail != 0 &&
        (now_us - last_fail) < GC_PRED_ABORT_SHRINK_FAIL_COOLDOWN_US) {
        GC_DIAG_ADD(gc_pred_abort_relieve_skip);
        return false;
    }

    proc_time_fine_i last =
        __atomic_load_n(&gc_last_pred_abort_shrink_at_us, __ATOMIC_RELAXED);
    if (last != 0 &&
        (now_us - last) < GC_PRED_ABORT_SHRINK_MIN_INTERVAL_US) {
        GC_DIAG_ADD(gc_pred_abort_relieve_skip);
        return false;
    }

    __atomic_store_n(&gc_last_pred_abort_shrink_at_us, now_us, __ATOMIC_RELAXED);
    uint32_t attempted[GC_PRED_ABORT_SHRINK_MAX_TRIES];
    uint32_t attempted_cnt = 0;
    bool shrink_succeeded = false;

    for (uint32_t pass = 0; pass < 2 && attempted_cnt < GC_PRED_ABORT_SHRINK_MAX_TRIES;
         pass++) {
        uint32_t util_limit = (pass == 0) ?
            GC_PRED_ABORT_SHRINK_STRICT_MAX_UTIL_PCT :
            GC_PRED_ABORT_SHRINK_MAX_UTIL_PCT;
        size_t slack_limit = (pass == 0) ?
            (size_t)GC_PRED_ABORT_SHRINK_STRICT_MIN_SLACK :
            (size_t)GC_PRED_ABORT_SHRINK_MIN_SLACK;

        while (attempted_cnt < GC_PRED_ABORT_SHRINK_MAX_TRIES) {
            uint32_t best_log = UINT32_MAX;
            size_t best_slack = 0;

            for (uint32_t i = 0; i < heap.n_log; i++) {
                if (i == avoid_log_id) {
                    continue;
                }

                bool already_tried = false;
                for (uint32_t j = 0; j < attempted_cnt; j++) {
                    if (attempted[j] == i) {
                        already_tried = true;
                        break;
                    }
                }
                if (already_tried) {
                    continue;
                }

                struct mlog *log = &heap.mlogs[i];
                if (log->accessible == 0 ||
                    __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
                    continue;
                }

                size_t cap = mlog_log_capacity(i);
                if (cap <= (size_t)INITIAL_LOG_SIZE * 8) {
                    continue;
                }
                uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
                if ((size_t)woff >= cap) {
                    continue;
                }
                size_t slack = cap - (size_t)woff;
                if (slack < slack_limit) {
                    continue;
                }
                uint32_t util_pct = (uint32_t)(((uint64_t)woff * 100ULL) / cap);
                if (util_pct > util_limit) {
                    continue;
                }
                if (slack > best_slack) {
                    best_slack = slack;
                    best_log = i;
                }
            }

            if (best_log == UINT32_MAX) {
                break;
            }

            attempted[attempted_cnt++] = best_log;
            GC_DIAG_ADD(gc_pred_abort_shrink_try);
            if (log_shrinkage(best_log)) {
                GC_DIAG_ADD(gc_pred_abort_shrink_succ);
                shrink_succeeded = true;
                if (avoid_log_id < heap.n_log &&
                    mlog_gc_backup_can_fit_quick(avoid_log_id)) {
                    __atomic_store_n(&gc_last_pred_abort_relieve_fail_at_us, 0,
                                     __ATOMIC_RELAXED);
                    return true;
                }
            }
        }
    }

    if (!shrink_succeeded) {
        if (attempted_cnt == 0) {
            GC_DIAG_ADD(gc_pred_abort_relieve_no_candidate);
        }
        __atomic_store_n(&gc_last_pred_abort_relieve_fail_at_us, now_us,
                         __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&gc_last_pred_abort_relieve_fail_at_us, 0,
                         __ATOMIC_RELAXED);
    }
    return shrink_succeeded;
}

static void
_gc_activate_batch_if_needed(void)
{
    if (!gc_batch_active && gc_head >= 0) {
        gc_batch_active = true;
    }
}

static void
_gc_apply_pending_front_locked(void)
{
    if (gc_head >= 0) {
        return;
    }

    bool moved = false;
    for (uint32_t i = 0; i < heap.n_log; i++) {
        if (!gc_pending_front[i]) {
            continue;
        }
        if (gc_in_queue[i]) {
            _gc_queue_unlink(i);
        }
        _gc_queue_push_head(i);
        gc_pending_front[i] = false;
        moved = true;
    }
    if (moved) {
        gc_batch_active = true;
        gc_front_lock = true;
        pthread_cond_signal(&gc_cv);
    }
}

static void
_gc_queue_unlink(uint32_t log_id)
{
    int32_t prev = gc_prev[log_id];
    int32_t next = gc_next[log_id];

    if (prev >= 0) {
        gc_next[prev] = next;
    } else {
        gc_head = next;
    }

    if (next >= 0) {
        gc_prev[next] = prev;
    } else {
        gc_tail = prev;
    }

    gc_prev[log_id] = -1;
    gc_next[log_id] = -1;
    gc_in_queue[log_id] = false;
    if (gc_queue_len_cur > 0) {
        gc_queue_len_cur--;
    }
}

static void
_gc_queue_push_head(uint32_t log_id)
{
    if (gc_head < 0) {
        gc_head = (int32_t)log_id;
        gc_tail = (int32_t)log_id;
        gc_prev[log_id] = -1;
        gc_next[log_id] = -1;
    } else {
        gc_prev[gc_head] = (int32_t)log_id;
        gc_next[log_id] = gc_head;
        gc_prev[log_id] = -1;
        gc_head = (int32_t)log_id;
    }
    gc_in_queue[log_id] = true;
    gc_queue_len_cur++;
    if (gc_queue_len_cur > gc_queue_len_peak) {
        gc_queue_len_peak = gc_queue_len_cur;
    }
}

static void
_gc_queue_push_tail(uint32_t log_id)
{
    if (gc_tail < 0) {
        gc_head = (int32_t)log_id;
        gc_tail = (int32_t)log_id;
        gc_prev[log_id] = -1;
        gc_next[log_id] = -1;
    } else {
        gc_next[gc_tail] = (int32_t)log_id;
        gc_prev[log_id] = gc_tail;
        gc_next[log_id] = -1;
        gc_tail = (int32_t)log_id;
    }
    gc_in_queue[log_id] = true;
    gc_queue_len_cur++;
    if (gc_queue_len_cur > gc_queue_len_peak) {
        gc_queue_len_peak = gc_queue_len_cur;
    }
}

static int32_t
_gc_queue_pop_head(void)
{
    if (gc_head < 0) {
        return -1;
    }

    int32_t log_id = gc_head;
    _gc_queue_unlink((uint32_t)log_id);
    return log_id;
}

static void *
gc_main(void *data)
{
#ifdef __APPLE__
    pthread_setname_np("mlogGC");
#else
    pthread_setname_np(pthread_self(), "mlogGC");
#endif

    log_info("mlog GC thread started");
    proc_time_i round_started = time_proc_sec();
    uint32_t round_logs = 0;
    proc_time_i last_profile_at = 0;
    proc_time_i last_diag_at = 0;
    proc_time_i last_low_space_probe_at = 0;
    uint32_t cached_low_space_logs = 0;

    while (true) {
        uint32_t profile_interval = _gc_profile_interval();
        if (profile_interval > 0) {
            proc_time_i now = time_proc_sec();
            if (last_profile_at == 0 || (now - last_profile_at) >= (proc_time_i)profile_interval) {
                pthread_mutex_lock(&gc_mtx);
                uint32_t qlen = _gc_queue_len_locked();
                int32_t head = gc_head;
                int32_t tail = gc_tail;
                bool batch = gc_batch_active;
                bool front_lock = gc_front_lock;
                pthread_mutex_unlock(&gc_mtx);
                log_info("mlog gc heartbeat qlen=%" PRIu32 " head=%" PRIi32
                         " tail=%" PRIi32 " batch=%d front_lock=%d",
                         qlen, head, tail, batch ? 1 : 0, front_lock ? 1 : 0);
                last_profile_at = now;
            }
        }

        {
            uint32_t diag_interval = _gc_diag_interval();
            if (diag_interval > 0) {
                proc_time_i now = time_proc_sec();
                if (last_diag_at == 0 || (now - last_diag_at) >= (proc_time_i)diag_interval) {
                    _gc_log_diag(now);
                    last_diag_at = now;
                }
            }
        }

        pthread_mutex_lock(&gc_mtx);
        while (!stop && gc_head < 0) {
            pthread_cond_wait(&gc_cv, &gc_mtx);
        }
        if (stop && gc_head < 0) {
            pthread_mutex_unlock(&gc_mtx);
            break;
        }

        int32_t log_id = _gc_queue_pop_head();
        pthread_mutex_unlock(&gc_mtx);

        if (log_id >= 0) {
            log_verb("mlog gc dequeue log=%" PRIu32, (uint32_t)log_id);
            proc_time_i now = time_proc_sec();
            struct mlog *log = &heap.mlogs[log_id];
            uint8_t gc_relocating =
                __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED);
            uint32_t gc_cursor =
                __atomic_load_n(&log->gc_cursor, __ATOMIC_RELAXED);
            uint32_t gc_stop_offset =
                __atomic_load_n(&log->gc_stop_offset, __ATOMIC_RELAXED);
            bool gc_continuing = (gc_relocating != 0 &&
                                  gc_stop_offset > 0 &&
                                  gc_cursor < gc_stop_offset);
            bool low_space = _gc_low_space((uint32_t)log_id);
            proc_time_i min_interval =
                _gc_min_interval_for_log((uint32_t)log_id, low_space);
            if (log->accessible == 0) {
                GC_DIAG_ADD(gc_skip_not_accessible);
                GC_LOG_STAT_INC((uint32_t)log_id, skip_not_accessible);
                log_verb("mlog gc skip log=%" PRIu32 " reason=not_accessible",
                         (uint32_t)log_id);
                continue;
            }
            if (!gc_continuing &&
                (now - log->garbage_collection_at) < min_interval) {
                GC_DIAG_ADD(gc_skip_min_interval);
                GC_LOG_STAT_INC((uint32_t)log_id, skip_min_interval);
                log_verb("mlog gc skip log=%" PRIu32 " reason=min_interval",
                         (uint32_t)log_id);
                continue;
            }
            proc_time_i last_no_benefit =
                __atomic_load_n(&log->last_no_benefit_gc_at, __ATOMIC_RELAXED);
            if (!gc_continuing && !low_space) {
                if (last_no_benefit != 0 &&
                    (now - last_no_benefit) <
                        (proc_time_i)_gc_no_benefit_interval()) {
                    GC_DIAG_ADD(gc_skip_no_benefit);
                    GC_LOG_STAT_INC((uint32_t)log_id, skip_no_benefit);
                    log_verb("mlog gc skip log=%" PRIu32 " reason=no_benefit",
                             (uint32_t)log_id);
                    continue;
                }
            }
            if (!gc_continuing && low_space) {
                proc_time_i low_space_retry =
                    _gc_pred_abort_retry_interval((uint32_t)log_id);
                if (last_no_benefit != 0 &&
                    (now - last_no_benefit) < low_space_retry) {
                    GC_DIAG_ADD(gc_skip_no_benefit);
                    GC_LOG_STAT_INC((uint32_t)log_id, skip_no_benefit);
                    continue;
                }
            }
            if (!gc_continuing &&
                _gc_reclaim_too_small((uint32_t)log_id, low_space)) {
                GC_DIAG_ADD(gc_skip_no_benefit);
                GC_LOG_STAT_INC((uint32_t)log_id, skip_no_benefit);
                __atomic_store_n(&log->last_no_benefit_gc_at, now,
                                 __ATOMIC_RELAXED);
                continue;
            }
            if (!gc_continuing) {
                bool can_fit = mlog_gc_backup_can_fit_quick((uint32_t)log_id);
                proc_time_i retry_interval =
                    _gc_pred_abort_retry_interval((uint32_t)log_id);
                if (!can_fit && low_space &&
                    last_no_benefit != 0 &&
                    (now - last_no_benefit) < retry_interval) {
                    GC_DIAG_ADD(gc_skip_pred_abort);
                    GC_LOG_STAT_INC((uint32_t)log_id, skip_pred_abort);
                    log_verb("mlog gc skip log=%" PRIu32
                             " reason=pred_abort_cooldown",
                             (uint32_t)log_id);
                    continue;
                }
                if (!can_fit &&
                    _gc_try_pred_abort_full_can_fit((uint32_t)log_id, low_space)) {
                    can_fit = true;
                }
                if (!can_fit && low_space &&
                    _gc_try_relieve_pred_abort_pressure((uint32_t)log_id,
                                                        false, low_space)) {
                    can_fit = mlog_gc_backup_can_fit_quick((uint32_t)log_id);
                    if (!can_fit &&
                        _gc_try_pred_abort_full_can_fit((uint32_t)log_id, low_space)) {
                        can_fit = true;
                    }
                }
                if (!can_fit) {
                    GC_DIAG_ADD(gc_skip_pred_abort);
                    GC_LOG_STAT_INC((uint32_t)log_id, skip_pred_abort);
                    _gc_note_pred_abort_cooldown(log, now, retry_interval);
                    log_verb("mlog gc skip log=%" PRIu32 " reason=pred_abort",
                             (uint32_t)log_id);
                    continue;
                }
            }
            uint16_t w_ref = __atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED);
            uint16_t r_ref = __atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED);
            uint32_t fg_guard = mlog_fast_reader_guard_count();
            uint8_t gc_in_prog =
                __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
            if (w_ref == 0 && r_ref > 0 && fg_guard == 0 && gc_in_prog == 0 &&
                LOG_GC_BUSY_SPIN_US > 0 &&
                (low_space || gc_continuing)) {
                proc_time_fine_i spin_deadline =
                    time_proc_us() + (proc_time_fine_i)LOG_GC_BUSY_SPIN_US;
                do {
                    usleep(20);
                    w_ref = __atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED);
                    r_ref = __atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED);
                    fg_guard = mlog_fast_reader_guard_count();
                    gc_in_prog =
                        __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
                    if (w_ref > 0 || r_ref == 0 || fg_guard > 0 || gc_in_prog != 0) {
                        break;
                    }
                } while (!__atomic_load_n(&stop, __ATOMIC_RELAXED) &&
                         time_proc_us() < spin_deadline);
            }

            if (w_ref > 0 || r_ref > 0 || fg_guard > 0 || gc_in_prog != 0) {
                GC_DIAG_ADD(gc_skip_busy);
                GC_LOG_STAT_INC((uint32_t)log_id, skip_busy);
                if (w_ref > 0) {
                    GC_DIAG_ADD(gc_skip_busy_w_ref);
                }
                if (r_ref > 0) {
                    GC_DIAG_ADD(gc_skip_busy_r_ref);
                }
                if (gc_in_prog != 0) {
                    GC_DIAG_ADD(gc_skip_busy_gc_in_progress);
                }
                log_verb("mlog gc skip log=%" PRIu32 " reason=busy",
                         (uint32_t)log_id);
                bool do_requeue = low_space;
                if (!do_requeue && gc_last_busy_requeue_at != NULL) {
                    proc_time_i last_busy =
                        __atomic_load_n(&gc_last_busy_requeue_at[log_id],
                                        __ATOMIC_RELAXED);
                    if (last_busy == 0 ||
                        (now - last_busy) >= LOG_GC_BUSY_REQUEUE_MIN_INTERVAL) {
                        do_requeue = true;
                    }
                }
                if (do_requeue &&
                    !__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
                    GC_DIAG_ADD(gc_skip_busy_requeue);
                    GC_LOG_STAT_INC((uint32_t)log_id, skip_busy_requeue);
                    if (gc_last_busy_requeue_at != NULL) {
                        __atomic_store_n(&gc_last_busy_requeue_at[log_id], now,
                                         __ATOMIC_RELAXED);
                    }
                    mlog_schedule_gc(log_id);
                } else {
                    GC_DIAG_ADD(gc_skip_busy_drop);
                    GC_LOG_STAT_INC((uint32_t)log_id, skip_busy_drop);
                }
                continue;
            }
            log_verb("mlog gc start log=%" PRIu32, (uint32_t)log_id);
#if LOG_GC_PROFILE_INTERVAL > 0
            proc_time_i gc_started = time_proc_sec();
#endif
            garbage_collection((uint32_t)log_id);
#if LOG_GC_PROFILE_INTERVAL > 0
            proc_time_i gc_finished = time_proc_sec();
#endif
            log_verb("mlog gc returned log=%" PRIu32, (uint32_t)log_id);
#if LOG_GC_PROFILE_INTERVAL > 0
            log_info("mlog gc profile log=%" PRIu32 " dur=%" PRIi32 "s",
                     (uint32_t)log_id, (gc_finished - gc_started));
#endif
            GC_DIAG_ADD(gc_exec_runs);
            int32_t last_done = __atomic_load_n(&gc_last_done_log, __ATOMIC_RELAXED);
            if (last_done == log_id) {
                __atomic_add_fetch(&gc_same_log_streak, 1, __ATOMIC_RELAXED);
            } else {
                __atomic_store_n(&gc_same_log_streak, 1, __ATOMIC_RELAXED);
            }
            __atomic_store_n(&gc_last_done_log, log_id, __ATOMIC_RELAXED);

            pthread_mutex_lock(&gc_mtx);
            if (gc_head < 0) {
                gc_batch_active = false;
                gc_front_lock = false;
                _gc_apply_pending_front_locked();
            }
            pthread_mutex_unlock(&gc_mtx);

            round_logs++;
            uint32_t max_logs = _gc_round_max_logs();
            uint32_t max_secs = _gc_round_max_seconds();
            proc_time_i now_after = time_proc_sec();
            bool over_logs = (max_logs > 0 && round_logs >= max_logs);
            bool over_secs = (max_secs > 0 &&
                              (now_after - round_started) >= (proc_time_i)max_secs);
            if (over_logs || over_secs) {
                useconds_t yield_us = GC_BATCH_YIELD_DEFAULT_US;
                if (heap.heap_size <= (size_t)(6ULL * GiB)) {
                    if (low_space || gc_continuing) {
                        yield_us = GC_BATCH_YIELD_PRESSURE_US;
                    } else {
                        if (last_low_space_probe_at == 0 ||
                            (now_after - last_low_space_probe_at) >= 1) {
                            cached_low_space_logs = _gc_low_space_log_count();
                            last_low_space_probe_at = now_after;
                        }
                        if (cached_low_space_logs > 0) {
                            yield_us = GC_BATCH_YIELD_PRESSURE_US;
                        }
                    }
                } else {
                    if (low_space || gc_continuing) {
                        yield_us = GC_BATCH_YIELD_PRESSURE_US;
                    }
                    uint32_t qlen_snapshot = 0;
                    pthread_mutex_lock(&gc_mtx);
                    qlen_snapshot = gc_queue_len_cur;
                    pthread_mutex_unlock(&gc_mtx);
                    if (heap.heap_size >= (size_t)(32ULL << 30) &&
                        !low_space && !gc_continuing) {
                        if (qlen_snapshot <= 1u) {
                            yield_us = 2000u;
                        } else if (qlen_snapshot <= 3u &&
                                   yield_us < 1000u) {
                            yield_us = 1000u;
                        }
                    }
                    if (qlen_snapshot >= GC_BATCH_BACKLOG_SEVERE_WATERMARK) {
                        yield_us = 0;
                    } else if (qlen_snapshot >= GC_BATCH_BACKLOG_HIGH_WATERMARK &&
                               yield_us > GC_BATCH_YIELD_PRESSURE_US) {
                        yield_us = GC_BATCH_YIELD_PRESSURE_US;
                    }
                }
                if (yield_us > 0) {
                    usleep(yield_us);
                }
                round_started = now_after;
                round_logs = 0;
            }
        }
    }

    log_info("mlog GC thread stopped");
    return NULL;
}

static void *
background_main(void *data)
{
#ifdef __APPLE__
    pthread_setname_np("mlogBg");
#else
    pthread_setname_np(pthread_self(), "mlogBg");
#endif

    log_info("mlog background thread started");

    proc_time_i next_li_run = -1;
    uint32_t li_interval_cur = 0;
    uint64_t li_last_front_req_seen = 0;
    const uint64_t li_front_req_step = 16;
    const useconds_t active_sleep_us = 1000;
    const useconds_t idle_sleep_us = 5000;
    const useconds_t deep_idle_sleep_us = 10000;
    const useconds_t far_idle_sleep_us = 20000;

    while (!stop) {
        learnedindex_drain();
        if (_gc_disabled()) {
            usleep(deep_idle_sleep_us);
            continue;
        }

        proc_time_i now = time_proc_sec();
        uint32_t li_run_interval = _li_run_interval();
        if (li_run_interval == 0) {
            li_run_interval = 1;
        }
        if (li_interval_cur == 0) {
            li_interval_cur = li_run_interval;
        }
        if (li_interval_cur < li_run_interval) {
            li_interval_cur = li_run_interval;
        }
        if (next_li_run < 0) {
            next_li_run = now + (proc_time_i)li_interval_cur;
        }

        /*
         * Foreground no-space requests are a strong signal that stale bytes
         * should be discovered earlier; pull LI scan in when pressure rises.
         */
        uint64_t front_req_now =
            __atomic_load_n(&gc_front_req, __ATOMIC_RELAXED);
        uint64_t front_req_delta = front_req_now - li_last_front_req_seen;
        if (front_req_delta >= li_front_req_step ||
            front_req_now < li_last_front_req_seen) {
            li_last_front_req_seen = front_req_now;
            if (li_interval_cur > li_run_interval) {
                li_interval_cur = li_run_interval;
            }
            if (next_li_run < 0 ||
                (next_li_run - now) > (proc_time_i)li_run_interval) {
                next_li_run = now + (proc_time_i)li_run_interval;
            }
        }

        if (now >= next_li_run) {
            bool gc_has_backlog = false;
            pthread_mutex_lock(&gc_mtx);
            gc_has_backlog = (gc_head >= 0) || gc_batch_active || gc_front_lock;
            pthread_mutex_unlock(&gc_mtx);

            uint32_t low_space_logs = _gc_low_space_log_count();
            bool run_li_now = !gc_has_backlog;

            if (run_li_now) {
                proc_time_fine_i li_started = time_proc_us();
                bool did_gc = learnedindex_run(now);
                proc_time_fine_i li_dur_us = time_proc_us() - li_started;

                if (gc_has_backlog || low_space_logs > 0) {
                    li_interval_cur = li_run_interval;
                } else if (!did_gc || li_dur_us >= (proc_time_fine_i)LI_BACKOFF_DUR_US) {
                    uint32_t next = li_interval_cur << 1;
                    if (next < li_interval_cur) {
                        next = LI_INTERVAL_MAX;
                    }
                    if (next > LI_INTERVAL_MAX) {
                        next = LI_INTERVAL_MAX;
                    }
                    if (next < li_run_interval) {
                        next = li_run_interval;
                    }
                    li_interval_cur = next;
                } else {
                    li_interval_cur = li_run_interval;
                }
            } else {
                li_interval_cur = li_run_interval;
            }
            next_li_run = now + (proc_time_i)li_interval_cur;
        }
        proc_time_i until_li = 0;
        if (next_li_run > now) {
            until_li = next_li_run - now;
        }
        if (li_interval_cur >= LI_INTERVAL_MAX) {
            usleep(deep_idle_sleep_us);
        } else if (until_li > 1) {
            usleep(far_idle_sleep_us);
        } else if (li_interval_cur > li_run_interval) {
            usleep(idle_sleep_us);
        } else {
            usleep(active_sleep_us);
        }
    }

    log_info("mlog background thread stopped");
    return NULL;
}

void
background_setup(void)
{
    _gc_queue_init();
}

void
background_teardown(void)
{
    pthread_mutex_lock(&gc_mtx);
    pthread_cond_broadcast(&gc_cv);
    pthread_mutex_unlock(&gc_mtx);

    pthread_join(bg_tid, NULL);
    pthread_join(gc_tid, NULL);
    _gc_emit_bottleneck_summary();

    if (gc_next != NULL) {
        cc_free(gc_next);
        gc_next = NULL;
    }
    if (gc_prev != NULL) {
        cc_free(gc_prev);
        gc_prev = NULL;
    }
    if (gc_in_queue != NULL) {
        cc_free(gc_in_queue);
        gc_in_queue = NULL;
    }
    if (gc_pending_front != NULL) {
        cc_free(gc_pending_front);
        gc_pending_front = NULL;
    }
    if (gc_last_front_at != NULL) {
        cc_free(gc_last_front_at);
        gc_last_front_at = NULL;
    }
    if (gc_last_busy_requeue_at != NULL) {
        cc_free(gc_last_busy_requeue_at);
        gc_last_busy_requeue_at = NULL;
    }
    if (gc_last_pred_probe_at_us != NULL) {
        cc_free(gc_last_pred_probe_at_us);
        gc_last_pred_probe_at_us = NULL;
    }
    if (gc_last_pred_probe_front_req != NULL) {
        cc_free(gc_last_pred_probe_front_req);
        gc_last_pred_probe_front_req = NULL;
    }
    if (gc_last_full_fit_check_at_us != NULL) {
        cc_free(gc_last_full_fit_check_at_us);
        gc_last_full_fit_check_at_us = NULL;
    }
    if (gc_last_tail_enq_at_us != NULL) {
        cc_free(gc_last_tail_enq_at_us);
        gc_last_tail_enq_at_us = NULL;
    }
    if (gc_log_stats != NULL) {
        cc_free(gc_log_stats);
        gc_log_stats = NULL;
    }
    gc_head = -1;
    gc_tail = -1;
    gc_batch_active = false;
    gc_front_lock = false;
    gc_queue_len_cur = 0;
    gc_queue_len_peak = 0;
}

void
start_background_thread(void *arg)
{
    background_setup();

    int ret = pthread_create(&bg_tid, NULL, background_main, arg);
    if (ret != 0) {
        log_crit("pthread create failed for mlog background thread: %s",
            strerror(ret));
        exit(EX_OSERR);
    }

    ret = pthread_create(&gc_tid, NULL, gc_main, NULL);
    if (ret != 0) {
        log_crit("pthread create failed for mlog GC thread: %s",
            strerror(ret));
        exit(EX_OSERR);
    }
}

void
mlog_schedule_gc(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return;
    }
    if (__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        return;
    }
    if (_gc_disabled()) {
        return;
    }
    if (__atomic_load_n(&heap.mlogs[log_id].gc_in_progress,
                        __ATOMIC_RELAXED) != 0) {
        return;
    }
    if (gc_last_tail_enq_at_us != NULL) {
        proc_time_fine_i now_us = _gc_tail_now_us_cached();
        proc_time_fine_i last_us =
            __atomic_load_n(&gc_last_tail_enq_at_us[log_id], __ATOMIC_RELAXED);
        if (last_us != 0 &&
            (now_us - last_us) < (proc_time_fine_i)GC_TAIL_ENQ_MIN_INTERVAL_US) {
            return;
        }
        __atomic_store_n(&gc_last_tail_enq_at_us[log_id], now_us, __ATOMIC_RELAXED);
    }

    pthread_mutex_lock(&gc_mtx);
    if (!gc_in_queue[log_id]) {
        _gc_queue_push_tail(log_id);
        _gc_activate_batch_if_needed();
        log_verb("mlog gc enqueue tail log=%" PRIu32 " qlen=%" PRIu32,
                 log_id, _gc_queue_len_locked());
        pthread_cond_signal(&gc_cv);
    } else {
    }
    pthread_mutex_unlock(&gc_mtx);
}

void
mlog_schedule_gc_front(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return;
    }
    if (__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        return;
    }
    if (_gc_disabled()) {
        return;
    }
    proc_time_i now = time_proc_sec();
    struct mlog *log = &heap.mlogs[log_id];
    bool low_space = _gc_low_space(log_id);
    proc_time_i min_interval = _gc_min_interval_for_log(log_id, low_space);
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return;
    }
    if ((now - log->garbage_collection_at) < min_interval) {
        return;
    }
    bool can_fit = mlog_gc_backup_can_fit_quick(log_id);
    if (!can_fit && _gc_try_pred_abort_full_can_fit(log_id, low_space)) {
        can_fit = true;
    }
    if (!can_fit) {
        proc_time_i last_no_benefit =
            __atomic_load_n(&log->last_no_benefit_gc_at, __ATOMIC_RELAXED);
        proc_time_i retry_interval = _gc_pred_abort_retry_interval(log_id);
        if (last_no_benefit != 0 &&
            (now - last_no_benefit) < retry_interval) {
            return;
        }
        bool probe_allowed =
            low_space && _gc_allow_pred_abort_probe(log_id, true);
        if (low_space) {
            if (last_no_benefit == 0 ||
                (now - last_no_benefit) >= retry_interval) {
                mlog_schedule_gc(log_id);
            }
        }
        if (!probe_allowed) {
            _gc_note_pred_abort_cooldown(log, now, retry_interval);
            return;
        }
        log_verb("mlog gc front continue log=%" PRIu32 " reason=pred_abort_probe",
                 log_id);
    }
    if (_gc_reclaim_too_small(log_id, low_space)) {
        __atomic_store_n(&log->last_no_benefit_gc_at, now, __ATOMIC_RELAXED);
        return;
    }

    if (!low_space) {
        proc_time_i last_emergency =
            __atomic_load_n(&log->last_emergency_gc_at, __ATOMIC_RELAXED);
        if (last_emergency != 0 &&
            (now - last_emergency) <
                (proc_time_i)_gc_emergency_min_interval()) {
            return;
        }
        proc_time_i last_no_benefit =
            __atomic_load_n(&log->last_no_benefit_gc_at, __ATOMIC_RELAXED);
        if (last_no_benefit != 0 &&
            (now - last_no_benefit) < (proc_time_i)_gc_no_benefit_interval()) {
            return;
        }

        proc_time_i last_front_issue =
            __atomic_load_n(&gc_last_front_issue, __ATOMIC_RELAXED);
        if (LOG_GC_FRONT_GLOBAL_MIN_INTERVAL > 0 &&
            last_front_issue != 0 &&
            (now - last_front_issue) < LOG_GC_FRONT_GLOBAL_MIN_INTERVAL) {
            mlog_schedule_gc(log_id);
            return;
        }

        if (LOG_GC_FRONT_LOG_MIN_INTERVAL > 0 && gc_last_front_at != NULL) {
            proc_time_i last_front_log =
                __atomic_load_n(&gc_last_front_at[log_id], __ATOMIC_RELAXED);
            if (last_front_log != 0 &&
                (now - last_front_log) < LOG_GC_FRONT_LOG_MIN_INTERVAL) {
                mlog_schedule_gc(log_id);
                return;
            }
        }
        int32_t last_done = __atomic_load_n(&gc_last_done_log, __ATOMIC_RELAXED);
        uint32_t streak = __atomic_load_n(&gc_same_log_streak, __ATOMIC_RELAXED);
        if (LOG_GC_FRONT_MAX_STREAK > 0 &&
            last_done == (int32_t)log_id &&
            streak >= LOG_GC_FRONT_MAX_STREAK) {
            mlog_schedule_gc(log_id);
            return;
        }
    }

    pthread_mutex_lock(&gc_mtx);
    if (gc_batch_active || gc_front_lock) {
        gc_pending_front[log_id] = true;
        if (!gc_in_queue[log_id]) {
            _gc_queue_push_tail(log_id);
            log_verb("mlog gc enqueue pending log=%" PRIu32 " qlen=%" PRIu32,
                     log_id, _gc_queue_len_locked());
            pthread_cond_signal(&gc_cv);
        }
        pthread_mutex_unlock(&gc_mtx);
        return;
    }
    if (gc_in_queue[log_id]) {
        _gc_queue_unlink(log_id);
    }
    _gc_queue_push_head(log_id);
    _gc_activate_batch_if_needed();
    gc_front_lock = true;
    __atomic_store_n(&gc_last_front_issue, now, __ATOMIC_RELAXED);
    if (gc_last_front_at != NULL) {
        __atomic_store_n(&gc_last_front_at[log_id], now, __ATOMIC_RELAXED);
    }
    log_verb("mlog gc enqueue head log=%" PRIu32 " qlen=%" PRIu32,
             log_id, _gc_queue_len_locked());
    __atomic_store_n(&log->last_emergency_gc_at, now, __ATOMIC_RELAXED);
    pthread_cond_signal(&gc_cv);
    pthread_mutex_unlock(&gc_mtx);
}

void
mlog_report_gc_result(uint32_t log_id, uint32_t moved, uint32_t deleted)
{
    if (log_id >= heap.n_log) {
        return;
    }
    (void)moved;

    proc_time_i now = time_proc_sec();

    if (deleted <= _gc_no_benefit_deleted_threshold()) {
        __atomic_store_n(&heap.mlogs[log_id].last_no_benefit_gc_at, now,
                         __ATOMIC_RELAXED);
    }
}

void
mlog_gc_done(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return;
    }

    pthread_mutex_lock(&gc_mtx);
    if (gc_in_queue[log_id]) {
        _gc_queue_unlink((int32_t)log_id);
        log_verb("mlog gc queue removed log=%" PRIu32, log_id);
    }
    gc_pending_front[log_id] = false;
    pthread_mutex_unlock(&gc_mtx);
}
