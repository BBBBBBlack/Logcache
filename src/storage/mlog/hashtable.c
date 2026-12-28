#include "hashtable.h"
#include "item.h"
#include "learnedindex.h"
#include "mlog.h"

#include <cc_debug.h>
#include <cc_mm.h>
#include <cc_option.h>

#define XXH_INLINE_ALL
#include <hash/xxhash.h>

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sysexits.h>
#include <time.h>

#ifndef TRACE_BOX_LATENCY
#define TRACE_BOX_LATENCY 0
#endif

#if TRACE_BOX_LATENCY
enum {
    TRACE_BOX_KIND_HASH_GET = 2,
    TRACE_BOX_KIND_HASH_SET = 3,
};

void trace_box_hash_latency_record(uint8_t kind, uint64_t latency_ns)
    __attribute__((weak));

static inline uint64_t
trace_box_now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void
trace_box_record_hash_latency(uint8_t kind, uint64_t started_ns)
{
    if (trace_box_hash_latency_record != NULL) {
        trace_box_hash_latency_record(kind, trace_box_now_ns() - started_ns);
    }
}
#endif

#define EMPTY_LOG_ID UINT32_MAX
#define MAX_KICKS 52u

extern mlog_heapinfo_st heap;
extern mlog_options_st *mlog_options;
struct hash_table *hashtable = NULL;

static pthread_mutex_t cuckoo_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t ht_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static bool ht_lock_free_mode = false;
static bool ht_no_gc_fast_mode = false;
static bool ht_lock_free_collision_reclaim = false;
static bool ht_single_front_fast_put = false;
static struct hashtable_entry *spill_table = NULL;
static size_t spill_n_buckets = 0;
static size_t spill_mask = 0;
static size_t spill_items = 0;
static uint8_t *ht_admit_bits = NULL;
static size_t ht_admit_nbits = 0;
static size_t ht_admit_mask = 0;
static size_t ht_admit_set_bits = 0;
static size_t ht_admit_reset_threshold = 0;
static uint32_t ht_admit_resetting = 0;
static __thread bool ht_admit_bypass = false;
static uint8_t *ht_pressure_hot_cur = NULL;
static uint8_t *ht_pressure_hot_prev = NULL;
static size_t ht_pressure_hot_nbits = 0;
static size_t ht_pressure_hot_mask = 0;
static size_t ht_pressure_hot_mark_count = 0;
static uint32_t ht_pressure_hot_rotating = 0;
static uint32_t ht_pressure_hot_enabled = 0;
static __thread uint32_t ht_pressure_hot_sample_ctr = 0;
static size_t ht_pressure_scan_cursor_primary = 0;
static size_t ht_pressure_scan_cursor_spill = 0;
static proc_time_i ht_pressure_hot_active_until = 0;
static __thread proc_time_i ht_pressure_hot_now_cached = 0;
static __thread uint32_t ht_pressure_hot_now_cached_ctr = 0;
static __thread uint32_t ht_pressure_hot_disabled_skip = 0;
static pthread_mutex_t ht_pressure_victim_cache_lock = PTHREAD_MUTEX_INITIALIZER;

struct pressure_reclaim_candidate {
    size_t idx;
    __uint128_t raw;
    uint32_t log_id;
    uint32_t offset;
    uint32_t exp_time;
    size_t it_sz;
    bool cold;
    bool valid;
};

static struct pressure_reclaim_candidate *ht_pressure_victim_cache_primary = NULL;
static struct pressure_reclaim_candidate *ht_pressure_victim_cache_spill = NULL;
/* 64-bit hash collision probability is negligible for replay workloads. */
static bool ht_lock_free_trust_hash = true;

static inline void
_ht_advise_hugepage(void *ptr, size_t len)
{
#ifdef MADV_HUGEPAGE
    if (ptr == NULL || len == 0) {
        return;
    }
    long page_sz = sysconf(_SC_PAGESIZE);
    size_t step = (page_sz > 0) ? (size_t)page_sz : (size_t)4096;
    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t mask = step - 1u;
    uintptr_t aligned = addr & ~mask;
    size_t lead = (size_t)(addr - aligned);
    size_t adv_len = len + lead;
    size_t rem = adv_len % step;
    if (rem != 0) {
        adv_len += (step - rem);
    }
    if (adv_len >= len) {
        (void)madvise((void *)aligned, adv_len, MADV_HUGEPAGE);
    }
#else
    (void)ptr;
    (void)len;
#endif
}

#define HT_MAX_LOAD_PCT 90u
#define HT_LOCK_FREE_MAX_LOAD_PCT 50u
#define HT_TARGET_LOAD_PCT 80u
#define HT_LOCK_STRIPES_MIN 1024u
#define HT_LOCK_STRIPES_MAX 8192u
#define HT_LOW_LOAD_RETRY_MAX 16u
#define HT_HIGH_LOAD_RETRY_MAX 32u
#define HT_LOCK_FREE_FAIL_RETRY_MAX 16u
#define HT_LOCK_FREE_FAIL_RESIZE_MIN_LOAD_PCT 35u
#define HT_CUCKOO_BUSY_RETRY_MAX 8u
#define HT_CUCKOO_BUSY_YIELD_EVERY 4u
#define HT_CUCKOO_BUSY_FORCE_REPLACE_RETRY 3u
#define HT_CUCKOO_BUSY_FORCE_REPLACE_MIN_LOAD 0.92
#define HT_MAX_POWER 28u
#define HT_SINGLE_THREAD_INIT_POWER_CAP 26u
#define HT_LOCK_FREE_INIT_POWER_BUMP_HEAP_BYTES (4ULL << 30)
#define HT_LOCK_FREE_INIT_MIN_HEAP_BYTES (2ULL << 30)
#define HT_LOCK_FREE_INIT_MIN_POWER 23u
#define HT_LOCK_FREE_LARGE_HEAP_MIN_POWER 25u
#define HT_SPILL_MIN_POWER 18u
#define HT_SPILL_MAX_POWER 24u
#define HT_SPILL_ENABLE 0
#define HT_SPILL_MIN_HEAP_BYTES (256ULL << 20)
#define HT_COLLISION_ADMIT_MIN_HEAP_BYTES (96ULL << 30)
#define HT_COLLISION_ADMIT_MIN_LOAD 0.90
#define HT_COLLISION_ADMIT_KEEP_MASK 0x1u
#define HT_ADMIT_ENABLE 0
#define HT_ADMIT_BITS_POW 29u
#define HT_ADMIT_MIN_LOAD 0.95
#define HT_ADMIT_MAX_HEAP_BYTES (72ULL << 30)
#define HT_COLLISION_ADMIT_ENABLE 0
#define HT_COLLISION_SPILL_ENABLE 0
#define HT_COLLISION_SPILL_MIN_HEAP_BYTES (256ULL << 20)
#define HT_COLLISION_SPILL_MIN_LOAD_PCT 30u
#define HT_SPILL_PROMOTE_ON_GET 0
#define HT_SPILL_PROMOTE_GET_SAMPLE_MASK 0x1fu
#define HT_SPILL_PROMOTE_MAX_LOAD_PCT 48u
#define HT_PRESSURE_HOT_BITS_POW 22u
#define HT_PRESSURE_HOT_MIN_BITS_POW 18u
#define HT_PRESSURE_HOT_SAMPLE_MASK 0x3fu
#define HT_PRESSURE_HOT_DISABLED_SKIP 1024u
#define HT_PRESSURE_HOT_ROTATE_MARKS (1u << 15)
#define HT_PRESSURE_HOT_ACTIVE_SEC 120u
#define HT_PRESSURE_HOT_NOW_REFRESH_MASK 0xFFu
#define HT_PRESSURE_RECLAIM_BYTES_PER_BUCKET 512u
#define HT_PRESSURE_RECLAIM_MIN_SCAN_BUCKETS 1024u
#define HT_PRESSURE_RECLAIM_MAX_SCAN_BUCKETS (1u << 20)
#define HT_PRESSURE_RECLAIM_MAX_CANDIDATES 1024u
#define HT_PRESSURE_VICTIM_CACHE_CAP 1024u
#define HT_PRESSURE_VICTIM_CACHE_BATCH_MAX 16u
#define HT_LOCK_FREE_DIRECT_REPLACE_ENABLE 0
#define HT_LOCK_FREE_DIRECT_REPLACE_MIN_HEAP_BYTES (48ULL << 30)
#define HT_LOCK_FREE_DIRECT_REPLACE_MIN_LOAD_PCT 47u
#define HT_LOCK_FREE_RECLAIM_PROBE_MIN_LOAD_PCT 58u
#define HT_GET_PREFETCH 1
/*
 * Fast-path put counters are useful for deep diagnosis, but keeping them as
 * global atomics on every set adds measurable overhead to throughput tests.
 */
#define HT_FASTPATH_PUT_DIAG 0

#if HT_FASTPATH_PUT_DIAG
#define HT_FASTPATH_PUT_INC(counter)                                           \
    __atomic_add_fetch(&(counter), 1, __ATOMIC_RELAXED)
#else
#define HT_FASTPATH_PUT_INC(counter) do { (void)0; } while (0)
#endif

/* forward decls for helpers used in force-replace slow path */
static inline void _ht_rdlock(void);
static inline void _ht_unlock(void);
static inline void _lock_two(struct hash_table *ht, size_t a, size_t b);
static inline void _unlock_two(struct hash_table *ht, size_t a, size_t b);
static inline void _ht_items_inc(struct hash_table *ht);
static inline bool
_entry_key_match_addr(uint32_t log_id, uint32_t offset, const char *key,
                      uint32_t klen);
static inline bool
_item_addr_valid(uint8_t *base, size_t cap, uint32_t offset, size_t *it_sz);
static bool
_single_front_try_put_fast(struct item *it, uint64_t log_id, uint64_t offset,
                           uint64_t hv);
static bool
_hashtable_put_with_hv_slow(struct item *it, uint64_t log_id, uint64_t offset,
                            uint64_t hv);
static struct item *
_spill_get_with_hv(const char *key, uint32_t klen, uint64_t hv,
                   uint32_t *log_id, uint64_t *cas, uint32_t *offset,
                   bool pin_ref);
static bool
_spill_put(uint64_t hv, uint32_t log_id, uint32_t offset);
static void
_spill_delete_by_key_hv(const char *key, uint32_t klen, uint64_t hv);
static void
_spill_delete_by_addr_hv(uint64_t hv, uint32_t log_id, uint32_t offset);
static inline bool
_ht_admit_allow(uint64_t hv);

static __thread const size_t *ht_log_capacity_arr_cached = NULL;

static inline size_t
_log_capacity_fast(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return 0;
    }
    const size_t *caps = ht_log_capacity_arr_cached;
    if (caps == NULL) {
        caps = mlog_log_capacity_array();
        ht_log_capacity_arr_cached = caps;
        if (caps == NULL) {
            return 0;
        }
    }
    return __atomic_load_n(&caps[log_id], __ATOMIC_RELAXED);
}

static inline uint32_t
_pow2_ceil_u32(uint32_t v)
{
    if (v <= 1) {
        return 1;
    }
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1;
}

static inline size_t
_lock_count_for_buckets(size_t n_buckets)
{
    uint32_t target = HT_LOCK_STRIPES_MIN;
    if (mlog_options != NULL) {
        uint32_t n_thread = option_uint(&mlog_options->n_thread);
        if (n_thread > 0) {
            uint64_t wish = (uint64_t)n_thread * 256ULL;
            if (wish < HT_LOCK_STRIPES_MIN) {
                wish = HT_LOCK_STRIPES_MIN;
            }
            if (wish > HT_LOCK_STRIPES_MAX) {
                wish = HT_LOCK_STRIPES_MAX;
            }
            target = (uint32_t)wish;
        }
    }

    target = _pow2_ceil_u32(target);
    if ((size_t)target > n_buckets) {
        target = (uint32_t)n_buckets;
    }
    if (target == 0) {
        target = 1;
    }
    return (size_t)target;
}

static inline uint32_t
_ht_lock_free_max_load_pct(void)
{
    if (mlog_options != NULL &&
        option_uint(&mlog_options->n_thread) <= 1u &&
        heap.heap_size >= (size_t)(4ULL << 30) &&
        heap.heap_size < (size_t)(8ULL << 30)) {
        return 52u;
    }
    if (heap.heap_size <= (size_t)(1ULL << 30)) {
        return 62u;
    }
    if (heap.heap_size <= (size_t)(2ULL << 30)) {
        return 58u;
    }
    if (heap.heap_size >= (size_t)(64ULL << 30)) {
        return 50u;
    }
    if (heap.heap_size >= (size_t)(16ULL << 30)) {
        return 49u;
    }
    if (heap.heap_size >= (size_t)(8ULL << 30)) {
        return 48u;
    }
    return 47u;
}

static inline uint32_t
_ht_lock_free_reclaim_probe_min_load_pct(void)
{
    if (heap.heap_size >= (size_t)(64ULL << 30)) {
        return 62u;
    }
    if (heap.heap_size >= (size_t)(16ULL << 30)) {
        return 60u;
    }
    return HT_LOCK_FREE_RECLAIM_PROBE_MIN_LOAD_PCT;
}

static inline bool
_ht_pressure_victim_cache_enabled(void)
{
    /*
     * Victim cache helps large heaps avoid repeated long scans under pressure,
     * and is also useful on tiny replay heaps where force-reclaim retries are
     * frequent and repeatedly touch similar hash buckets.
     */
    return (heap.heap_size >= (size_t)(5ULL << 30)) ||
           (heap.heap_size <= (size_t)(2ULL << 30));
}

static inline size_t
_ht_pressure_victim_cache_cap(void)
{
    if (heap.heap_size <= (size_t)(1ULL << 30)) {
        return 128u;
    }
    if (heap.heap_size <= (size_t)(2ULL << 30)) {
        return 256u;
    }
    return (size_t)HT_PRESSURE_VICTIM_CACHE_CAP;
}

static inline bool
_ht_collision_spill_enabled(void)
{
    /*
     * On small/medium heaps, routing collision inserts to spill first can
     * amplify long-run set failures once spill saturates. Keep spill-first
     * collision handling for larger heaps only.
     */
    return heap.heap_size >= (size_t)(8ULL << 30);
}

static inline uint32_t
_target_power_for_items(size_t n_items, uint32_t min_power)
{
    uint32_t p = min_power;
    uint64_t scaled_items = (uint64_t)n_items * 100ULL;
    while (p < 28) {
        uint64_t scaled_buckets = ((uint64_t)1ULL << p) * HT_TARGET_LOAD_PCT;
        if (scaled_items <= scaled_buckets) {
            break;
        }
        p++;
    }
    return p;
}

static inline uint64_t
_xxh64_8_seed0(uint64_t x)
{
    uint64_t h = XXH_PRIME64_5 + 8u;
    h += x * XXH_PRIME64_2;
    h = ((h << 31) | (h >> (64 - 31))) * XXH_PRIME64_1;
    h ^= h >> 33;
    h *= XXH_PRIME64_2;
    h ^= h >> 29;
    h *= XXH_PRIME64_3;
    h ^= h >> 32;
    return h;
}

static inline uint64_t
_hash_key(const char *key, uint32_t klen)
{
    if (klen == sizeof(uint64_t)) {
        uint64_t bits = 0;
        cc_memcpy(&bits, key, sizeof(uint64_t));
        return _xxh64_8_seed0(bits);
    }
    return XXH64(key, (size_t)klen, 0);
}

static inline void
_ht_put_sample_commit(bool sampled, uint64_t started_ns)
{
    (void)sampled;
    (void)started_ns;
}

static inline size_t
_bucket_1(uint64_t hv, size_t mask)
{
    return (size_t)(hv & mask);
}

static inline size_t
_bucket_2(uint64_t hv, size_t mask)
{
    return (size_t)(((hv >> 32) ^ hv) & mask);
}

static inline uint32_t
_spill_bucket_candidates(uint64_t hv, size_t out[4])
{
    size_t cand[4];
    cand[0] = _bucket_1(hv, spill_mask);
    cand[1] = _bucket_2(hv, spill_mask);
    if (cand[1] == cand[0]) {
        cand[1] = (cand[0] + 1) & spill_mask;
    }

    uint64_t mix = hv ^ (hv >> 33) ^ (hv << 11) ^ 0x9e3779b97f4a7c15ULL;
    cand[2] = _bucket_1(mix, spill_mask);
    cand[3] = _bucket_2(mix, spill_mask);
    if (cand[3] == cand[2]) {
        cand[3] = (cand[2] + 1) & spill_mask;
    }

    uint32_t n = 0;
    for (uint32_t i = 0; i < 4; i++) {
        bool dup = false;
        for (uint32_t j = 0; j < n; j++) {
            if (out[j] == cand[i]) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out[n++] = cand[i];
        }
    }
    return n;
}

static inline bool
_spill_ready(void)
{
    return spill_table != NULL && spill_n_buckets > 0;
}

static inline size_t
_spill_items_load(void)
{
    return __atomic_load_n(&spill_items, __ATOMIC_RELAXED);
}

static inline void
_spill_items_inc(void)
{
    __atomic_add_fetch(&spill_items, 1, __ATOMIC_RELAXED);
}

static inline void
_spill_items_dec(void)
{
    size_t cur = __atomic_load_n(&spill_items, __ATOMIC_RELAXED);
    while (cur > 0 &&
           !__atomic_compare_exchange_n(&spill_items, &cur, cur - 1,
                                        false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
}

static inline bool
_ht_admit_allow(uint64_t hv)
{
    if (ht_admit_bits == NULL || ht_admit_nbits == 0) {
        return true;
    }
    size_t bit = (size_t)hv & ht_admit_mask;
    size_t byte_idx = bit >> 3;
    uint8_t mask = (uint8_t)(1u << (bit & 7u));
    uint8_t old = ht_admit_bits[byte_idx];
    if ((old & mask) != 0) {
        return true;
    }
    ht_admit_bits[byte_idx] = (uint8_t)(old | mask);
    size_t set_bits = __atomic_add_fetch(&ht_admit_set_bits, 1, __ATOMIC_RELAXED);
    if (ht_admit_reset_threshold > 0 &&
        set_bits >= ht_admit_reset_threshold) {
        uint32_t expect = 0;
        if (__atomic_compare_exchange_n(&ht_admit_resetting, &expect, 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            memset(ht_admit_bits, 0, ht_admit_nbits >> 3);
            __atomic_store_n(&ht_admit_set_bits, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&ht_admit_resetting, 0, __ATOMIC_RELAXED);
        }
    }
    return false;
}

static inline void
_ht_pressure_hot_mark(uint64_t hv)
{
    if (ht_pressure_hot_cur == NULL || ht_pressure_hot_nbits == 0) {
        return;
    }
    if (__atomic_load_n(&ht_pressure_hot_enabled, __ATOMIC_RELAXED) == 0) {
        return;
    }

    proc_time_i active_until =
        __atomic_load_n(&ht_pressure_hot_active_until, __ATOMIC_RELAXED);
    if (active_until == 0) {
        __atomic_store_n(&ht_pressure_hot_enabled, 0, __ATOMIC_RELAXED);
        return;
    }
    if ((ht_pressure_hot_now_cached_ctr++ & HT_PRESSURE_HOT_NOW_REFRESH_MASK) == 0u) {
        ht_pressure_hot_now_cached = time_proc_sec();
    }
    if (ht_pressure_hot_now_cached > active_until) {
        __atomic_store_n(&ht_pressure_hot_enabled, 0, __ATOMIC_RELAXED);
        return;
    }

    if ((ht_pressure_hot_sample_ctr++ & HT_PRESSURE_HOT_SAMPLE_MASK) != 0u) {
        return;
    }

    size_t bit = (size_t)hv & ht_pressure_hot_mask;
    size_t byte_idx = bit >> 3;
    uint8_t mask = (uint8_t)(1u << (bit & 7u));
    uint8_t old =
        __atomic_fetch_or(&ht_pressure_hot_cur[byte_idx], mask, __ATOMIC_RELAXED);
    if ((old & mask) != 0) {
        return;
    }

    size_t marks =
        __atomic_add_fetch(&ht_pressure_hot_mark_count, 1, __ATOMIC_RELAXED);
    if (marks < (size_t)HT_PRESSURE_HOT_ROTATE_MARKS) {
        return;
    }

    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&ht_pressure_hot_rotating, &expected, 1, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return;
    }

    if (ht_pressure_hot_prev != NULL && ht_pressure_hot_cur != NULL) {
        uint8_t *tmp = ht_pressure_hot_prev;
        ht_pressure_hot_prev = ht_pressure_hot_cur;
        ht_pressure_hot_cur = tmp;
        cc_memset(ht_pressure_hot_cur, 0, ht_pressure_hot_nbits >> 3);
        __atomic_store_n(&ht_pressure_hot_mark_count, 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&ht_pressure_hot_rotating, 0, __ATOMIC_RELAXED);
}

static inline void
_ht_pressure_hot_mark_maybe(uint64_t hv)
{
    if (ht_pressure_hot_disabled_skip != 0u) {
        ht_pressure_hot_disabled_skip--;
        return;
    }
    if (__atomic_load_n(&ht_pressure_hot_enabled, __ATOMIC_RELAXED) == 0) {
        ht_pressure_hot_disabled_skip = HT_PRESSURE_HOT_DISABLED_SKIP - 1u;
        return;
    }
    _ht_pressure_hot_mark(hv);
}

static inline bool
_ht_pressure_hot_recent(uint64_t hv)
{
    if (ht_pressure_hot_cur == NULL || ht_pressure_hot_prev == NULL ||
        ht_pressure_hot_nbits == 0) {
        return false;
    }

    size_t bit = (size_t)hv & ht_pressure_hot_mask;
    size_t byte_idx = bit >> 3;
    uint8_t mask = (uint8_t)(1u << (bit & 7u));
    uint8_t cur = __atomic_load_n(&ht_pressure_hot_cur[byte_idx], __ATOMIC_RELAXED);
    if ((cur & mask) != 0) {
        return true;
    }
    uint8_t prev =
        __atomic_load_n(&ht_pressure_hot_prev[byte_idx], __ATOMIC_RELAXED);
    return (prev & mask) != 0;
}

bool
hashtable_pressure_hot_recent_hash(uint64_t hv)
{
    return _ht_pressure_hot_recent(hv);
}

static inline size_t
_pressure_scan_budget(size_t n_buckets, size_t need_bytes)
{
    if (n_buckets == 0) {
        return 0;
    }

    size_t by_need =
        (need_bytes + (size_t)HT_PRESSURE_RECLAIM_BYTES_PER_BUCKET - 1u) /
        (size_t)HT_PRESSURE_RECLAIM_BYTES_PER_BUCKET;
    size_t budget = by_need;
    if (budget < (size_t)HT_PRESSURE_RECLAIM_MIN_SCAN_BUCKETS) {
        budget = (size_t)HT_PRESSURE_RECLAIM_MIN_SCAN_BUCKETS;
    }
    if (budget > (size_t)HT_PRESSURE_RECLAIM_MAX_SCAN_BUCKETS) {
        budget = (size_t)HT_PRESSURE_RECLAIM_MAX_SCAN_BUCKETS;
    }
    if (budget > n_buckets) {
        budget = n_buckets;
    }
    return budget;
}

static inline size_t
_pressure_scan_start(size_t *cursor, size_t n_buckets, size_t scan_budget)
{
    if (cursor == NULL || n_buckets == 0 || scan_budget == 0) {
        return 0;
    }
    size_t start =
        __atomic_fetch_add(cursor, scan_budget, __ATOMIC_RELAXED);
    if (start >= n_buckets) {
        start %= n_buckets;
    }
    return start;
}

static inline __uint128_t
_entry_pack(uint64_t hv, uint32_t log_id, uint32_t offset)
{
    return (((__uint128_t)hv) << 64) |
           (((__uint128_t)log_id) << 32) |
           (uint32_t)offset;
}

static inline void
_entry_unpack(__uint128_t packed, uint64_t *hv, uint32_t *log_id, uint32_t *offset)
{
    *hv = (uint64_t)(packed >> 64);
    *log_id = (uint32_t)((packed >> 32) & 0xffffffffu);
    *offset = (uint32_t)(packed & 0xffffffffu);
}

static inline __uint128_t
_entry_load(const struct hashtable_entry *e)
{
    return __atomic_load_n(&e->packed, __ATOMIC_ACQUIRE);
}

static inline __uint128_t
_entry_load_plain(const struct hashtable_entry *e)
{
    return e->packed;
}

static inline void
_entry_store(struct hashtable_entry *e, uint64_t hv, uint32_t log_id, uint32_t offset)
{
    __uint128_t packed = _entry_pack(hv, log_id, offset);
    if (ht_single_front_fast_put &&
        __atomic_load_n(&heap.mlog_in_GC, __ATOMIC_RELAXED) == UINT32_MAX) {
        e->packed = packed;
        return;
    }
#if defined(__x86_64__) || defined(__aarch64__)
    /*
     * GCC lowers 16-byte __atomic_store to libatomic calls on this toolchain.
     * On the lock-free hot path that call overhead is measurable; use inline
     * CAS store loop instead.
     */
    __uint128_t expected = e->packed;
    while (!__sync_bool_compare_and_swap(&e->packed, expected, packed)) {
        expected = e->packed;
    }
#else
    __atomic_store_n(&e->packed, packed, __ATOMIC_RELEASE);
#endif
}

static inline void
_entry_store_plain(struct hashtable_entry *e, uint64_t hv, uint32_t log_id,
        uint32_t offset)
{
    e->packed = _entry_pack(hv, log_id, offset);
}

static inline void
_entry_clear(struct hashtable_entry *e)
{
    __uint128_t packed = _entry_pack(0, EMPTY_LOG_ID, 0);
    __atomic_store_n(&e->packed, packed, __ATOMIC_RELEASE);
}

static inline bool
_entry_try_clear_if_match(struct hashtable_entry *e, __uint128_t raw)
{
    __uint128_t expected = raw;
    __uint128_t empty = _entry_pack(0, EMPTY_LOG_ID, 0);
    return __atomic_compare_exchange_n(&e->packed, &expected, empty, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static inline void
_entry_clear_plain(struct hashtable_entry *e)
{
    e->packed = _entry_pack(0, EMPTY_LOG_ID, 0);
}

static inline bool
_entry_snapshot(const struct hashtable_entry *e, uint64_t *hv, uint32_t *log_id,
        uint32_t *offset, __uint128_t *raw)
{
    __uint128_t packed = _entry_load(e);
    _entry_unpack(packed, hv, log_id, offset);
    if (*log_id == EMPTY_LOG_ID) {
        return false;
    }
    if (raw != NULL) {
        *raw = packed;
    }
    return true;
}

static inline bool
_entry_snapshot_plain(const struct hashtable_entry *e, uint64_t *hv,
        uint32_t *log_id, uint32_t *offset)
{
    __uint128_t packed = _entry_load_plain(e);
    uint64_t h = 0;
    uint32_t lid = EMPTY_LOG_ID;
    uint32_t off = 0;
    _entry_unpack(packed, &h, &lid, &off);
    if (lid == EMPTY_LOG_ID) {
        return false;
    }
    *hv = h;
    *log_id = lid;
    *offset = off;
    return true;
}

static inline bool
_entry_snapshot_plain_stable(const struct hashtable_entry *e, uint64_t *hv,
        uint32_t *log_id, uint32_t *offset)
{
    /*
     * Double-read guard: if a concurrent non-atomic 16-byte writer touches this
     * slot, mixed snapshots are likely to differ and we can fall back to atomic
     * snapshot.
     */
    __uint128_t p1 = _entry_load_plain(e);
    __uint128_t p2 = _entry_load_plain(e);
    if (p1 != p2) {
        return false;
    }
    _entry_unpack(p1, hv, log_id, offset);
    return *log_id != EMPTY_LOG_ID;
}

static inline bool
_entry_load_plain_stable_raw(const struct hashtable_entry *e, __uint128_t *packed)
{
    __uint128_t p1 = _entry_load_plain(e);
    __uint128_t p2 = _entry_load_plain(e);
    if (p1 != p2) {
        return false;
    }
    *packed = p1;
    return true;
}

static inline bool
_entry_snapshot_match(const struct hashtable_entry *e, __uint128_t raw)
{
    return _entry_load(e) == raw;
}

static inline struct item *
_entry_item_by_addr(uint32_t log_id, uint32_t offset)
{
    if (log_id == EMPTY_LOG_ID || log_id >= heap.n_log) {
        return NULL;
    }
    uint8_t *base = __atomic_load_n(&heap.mlogs[log_id].base, __ATOMIC_ACQUIRE);
    return (base == NULL) ? NULL : (struct item *)(base + offset);
}

static inline void
_log_wref_inc(struct mlog *log)
{
    if (log == NULL) {
        return;
    }
    __atomic_fetch_add(&log->w_refcount, 1u, __ATOMIC_RELAXED);
}

static inline void
_log_wref_dec(struct mlog *log)
{
    if (log == NULL) {
        return;
    }
    __atomic_fetch_sub(&log->w_refcount, 1u, __ATOMIC_RELAXED);
}

static inline void
_entry_unpin_log(uint32_t log_id)
{
    if (log_id < heap.n_log) {
        _log_wref_dec(&heap.mlogs[log_id]);
    }
}

static inline bool
_backup_pin_try(void)
{
    struct mlog *backup = heap.backup_mlog;
    if (backup == NULL) {
        return false;
    }
    if (__atomic_load_n(&backup->base_relocating, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    __atomic_fetch_add(&backup->w_refcount, 1, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&backup->base_relocating, __ATOMIC_ACQUIRE) != 0) {
        __atomic_fetch_sub(&backup->w_refcount, 1, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

static inline void
_backup_unpin(void)
{
    struct mlog *backup = heap.backup_mlog;
    if (backup != NULL) {
        __atomic_fetch_sub(&backup->w_refcount, 1, __ATOMIC_RELAXED);
    }
}

static inline bool
_item_addr_valid(uint8_t *base, size_t cap, uint32_t offset, size_t *it_sz)
{
    size_t off = (size_t)offset;
    if (base == NULL || off > cap || cap - off < ITEM_HDR_SIZE) {
        return false;
    }
    struct item *it = (struct item *)(base + off);
    if (it->klen == 0) {
        return false;
    }
    size_t sz = item_size(it->klen, it->vlen, it->olen);
    if (sz < ITEM_HDR_SIZE || sz > (cap - off)) {
        return false;
    }
    if (it_sz != NULL) {
        *it_sz = sz;
    }
    return true;
}

static inline bool
_entry_addr_valid(uint32_t log_id, uint32_t offset)
{
    if (log_id >= heap.n_log) {
        return false;
    }
    struct mlog *log = &heap.mlogs[log_id];

    for (uint32_t retry = 0; retry < 8; retry++) {
        if (__atomic_load_n(&log->base_relocating, __ATOMIC_ACQUIRE) != 0) {
            continue;
        }

        _log_wref_inc(log);
        if (__atomic_load_n(&log->base_relocating, __ATOMIC_ACQUIRE) != 0) {
            _entry_unpin_log(log_id);
            continue;
        }

        uint32_t woff =
            __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
        if ((size_t)offset + ITEM_HDR_SIZE > (size_t)woff) {
            _entry_unpin_log(log_id);
            return false;
        }

        uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
        size_t cap = _log_capacity_fast(log_id);
        if (cap > (size_t)woff) {
            cap = (size_t)woff;
        }
        bool ok_primary = _item_addr_valid(base, cap, offset, NULL);
        bool in_gc =
            (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) ||
            (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0);

        _entry_unpin_log(log_id);

        if (ok_primary) {
            return true;
        }

        /*
         * During GC, relinked entries may already point to offsets in backup
         * log before base swap completes.
         */
        if (in_gc) {
            if (!_backup_pin_try()) {
                return false;
            }
            uint32_t backup_woff = __atomic_load_n(&heap.backup_mlog->write_offset,
                                                   __ATOMIC_RELAXED);
            bool ok = false;
            if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)backup_woff) {
                size_t backup_cap = mlog_backup_capacity();
                if (backup_cap > (size_t)backup_woff) {
                    backup_cap = (size_t)backup_woff;
                }
                ok = _item_addr_valid(mlog_backup_base(), backup_cap,
                                      offset, NULL);
            }
            _backup_unpin();
            return ok;
        }

        return false;
    }

    return false;
}

static inline bool
_entry_addr_valid_quick(uint32_t log_id, uint32_t offset)
{
    if (log_id >= heap.n_log) {
        return false;
    }
    struct mlog *log = &heap.mlogs[log_id];
    if (log->accessible == 0) {
        return false;
    }
    if (__atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0) {
        return false;
    }
    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_RELAXED);
    if (base == NULL) {
        return false;
    }
    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    return ((size_t)offset + ITEM_HDR_SIZE) <= (size_t)woff;
}

static inline bool
_entry_reclaimable(uint32_t log_id, uint32_t offset, proc_time_i now)
{
    if (log_id >= heap.n_log) {
        return true;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (log->accessible == 0) {
        return true;
    }
    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    if ((size_t)offset + ITEM_HDR_SIZE > (size_t)woff) {
        return true;
    }

    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    size_t cap = _log_capacity_fast(log_id);
    if (cap > (size_t)woff) {
        cap = (size_t)woff;
    }
    bool found = false;
    bool is_deleted = false;
    bool is_expired = false;
    if (_item_addr_valid(base, cap, offset, NULL)) {
        struct item *it = (struct item *)(base + offset);
        is_deleted = item_is_deleted(it);
        is_expired = item_is_expired(it, now);
        found = true;
    } else {
        /*
         * During GC, entry offsets can temporarily reference backup log.
         */
        if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0 ||
            __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0) {
            if (_backup_pin_try()) {
                uint8_t *backup_base = mlog_backup_base();
                uint32_t backup_woff = __atomic_load_n(&heap.backup_mlog->write_offset,
                                                       __ATOMIC_RELAXED);
                if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)backup_woff) {
                    size_t backup_cap = mlog_backup_capacity();
                    if (backup_cap > (size_t)backup_woff) {
                        backup_cap = (size_t)backup_woff;
                    }
                    if (_item_addr_valid(backup_base, backup_cap, offset, NULL)) {
                        struct item *it = (struct item *)(backup_base + offset);
                        is_deleted = item_is_deleted(it);
                        is_expired = item_is_expired(it, now);
                        found = true;
                    }
                }
                _backup_unpin();
            }
        }
    }

    if (!found) {
        return true;
    }
    if (is_deleted || is_expired) {
        return true;
    }

    return false;
}

static inline uint64_t
_entry_victim_rank(const struct hashtable_entry *e, proc_time_i now)
{
    uint64_t hv;
    uint32_t log_id;
    uint32_t offset;
    if (!_entry_snapshot(e, &hv, &log_id, &offset, NULL)) {
        return 0;
    }
    if (!_entry_addr_valid(log_id, offset) || _entry_reclaimable(log_id, offset, now)) {
        return 1;
    }
    if (_ht_pressure_hot_recent(hv)) {
        return 3;
    }
    return 2;
}

static inline void
_retire_entry_item(uint32_t log_id, uint32_t offset, proc_time_i now,
                   bool force_delete, bool li_delete)
{
    if (log_id >= heap.n_log) {
        return;
    }

    struct mlog *log = &heap.mlogs[log_id];
    bool log_pinned = false;
    bool do_li_delete =
        li_delete &&
        (!ht_lock_free_mode || heap.heap_size >= (size_t)(16ULL << 30));
    struct item *it = NULL;
    size_t it_sz = 0;
    bool backup_pinned = false;

    if (!ht_lock_free_mode) {
        if (__atomic_load_n(&log->base_relocating, __ATOMIC_ACQUIRE) != 0) {
            return;
        }
        _log_wref_inc(log);
        log_pinned = true;
        if (__atomic_load_n(&log->base_relocating, __ATOMIC_ACQUIRE) != 0) {
            _entry_unpin_log(log_id);
            return;
        }
    }

    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    if (ht_lock_free_mode &&
        base != NULL &&
        __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) == 0 &&
        __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0 &&
        __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) == 0 &&
        (size_t)offset + ITEM_HDR_SIZE <= (size_t)woff) {
        it = (struct item *)(base + offset);
        size_t rem = (size_t)woff - (size_t)offset;
        size_t fast_sz = item_size(it->klen, it->vlen, it->olen);
        if (fast_sz >= ITEM_HDR_SIZE && fast_sz <= rem) {
            bool should_delete = force_delete || item_is_expired(it, now);
            if (should_delete && !item_is_deleted(it)) {
                it->deleted = 1;
                mlog_log_account_delete(log, (uint32_t)fast_sz);
            }
            if (do_li_delete) {
                learnedindex_record_delete(log_id, offset, it->expiration_time,
                                           item_li_tracked(it));
            }
            if (log_pinned) {
                _entry_unpin_log(log_id);
            }
            return;
        }
    }

    size_t cap = _log_capacity_fast(log_id);
    if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)woff) {
        if (cap > (size_t)woff) {
            cap = (size_t)woff;
        }
    } else {
        cap = 0;
    }
    bool gc_busy =
        (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) ||
        (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0) ||
        (__atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0);

    if (!gc_busy && _item_addr_valid(base, cap, offset, &it_sz)) {
        it = (struct item *)(base + offset);
    } else if (gc_busy) {
        if (_backup_pin_try()) {
            uint8_t *backup_base = mlog_backup_base();
            uint32_t backup_woff =
                __atomic_load_n(&heap.backup_mlog->write_offset, __ATOMIC_RELAXED);
            if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)backup_woff) {
                size_t backup_cap = mlog_backup_capacity();
                if (backup_cap > (size_t)backup_woff) {
                    backup_cap = (size_t)backup_woff;
                }
                if (_item_addr_valid(backup_base, backup_cap, offset, &it_sz)) {
                    it = (struct item *)(backup_base + offset);
                    backup_pinned = true;
                } else {
                    _backup_unpin();
                }
            } else {
                _backup_unpin();
            }
        }
    }

    if (it != NULL) {
        bool should_delete = force_delete || item_is_expired(it, now);
        if (should_delete && !item_is_deleted(it)) {
            it->deleted = 1;
            mlog_log_account_delete(log, (uint32_t)it_sz);
        }
        if (do_li_delete) {
            learnedindex_record_delete(log_id, offset, it->expiration_time,
                                       item_li_tracked(it));
        }
    }

    if (backup_pinned) {
        _backup_unpin();
    }
    if (log_pinned) {
        _entry_unpin_log(log_id);
    }
}

static inline struct item *
_entry_item_match(uint32_t log_id, uint32_t offset, const char *key, uint32_t klen,
        bool pin_ref)
{
    /* Trace keys are frequently 8-byte ids; avoid memcmp overhead on this hot path. */
    #define KEY_EQ_ITEM(_it, _k, _klen)                                      \
        (((_it)->klen == (_klen)) &&                                          \
         (((_klen) == sizeof(uint64_t)) ?                                     \
              ({                                                               \
                  uint64_t _a, _b;                                            \
                  cc_memcpy(&_a, item_key((_it)), sizeof(uint64_t));          \
                  cc_memcpy(&_b, (_k), sizeof(uint64_t));                     \
                  _a == _b;                                                    \
              })                                                               \
                                   :                                           \
              (memcmp(item_key((_it)), (_k), (_klen)) == 0)))

    if (ht_lock_free_mode) {
        if (log_id >= heap.n_log) {
            return NULL;
        }
        struct mlog *log = &heap.mlogs[log_id];
        for (uint32_t retry = 0; retry < 16; retry++) {
            bool pinned = false;
            if (__atomic_load_n(&log->base_relocating, __ATOMIC_ACQUIRE) != 0) {
                continue;
            }
            if (pin_ref) {
                _log_wref_inc(log);
                pinned = true;
                if (__atomic_load_n(&log->base_relocating, __ATOMIC_ACQUIRE) != 0) {
                    _entry_unpin_log(log_id);
                    continue;
                }
            }

            struct item *ret = NULL;
            uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
            uint32_t woff =
                __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
            size_t off = (size_t)offset;
            if (base != NULL && off + ITEM_HDR_SIZE <= (size_t)woff) {
                bool pin_ref_fast_no_gc =
                    pin_ref &&
                    ht_lock_free_trust_hash &&
                    __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) == 0 &&
                    __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0 &&
                    __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) == 0;
                bool read_fast_no_gc =
                    !pin_ref &&
                    ht_lock_free_trust_hash &&
                    __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) == 0 &&
                    __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0 &&
                    __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) == 0;
                /*
                 * In single-thread no-GC mode, entry lifetime is monotonic and
                 * we can skip full item-size validation on the hottest lookup
                 * path.
                 */
                if (pin_ref_fast_no_gc || read_fast_no_gc ||
                    (!pin_ref && ht_no_gc_fast_mode && ht_lock_free_trust_hash)) {
                    ret = (struct item *)(base + off);
                } else {
                    size_t cap = _log_capacity_fast(log_id);
                    if (cap > (size_t)woff) {
                        cap = (size_t)woff;
                    }
                    if (_item_addr_valid(base, cap, offset, NULL)) {
                        struct item *it = (struct item *)(base + off);
                        /*
                         * lock-free table uses 64-bit key hash for bucket routing.
                         * Keep steady-state get path light: first use write-offset
                         * bounded address check, then verify key content.
                         */
                        if (pin_ref || !ht_lock_free_trust_hash) {
                            if (KEY_EQ_ITEM(it, key, klen)) {
                                ret = it;
                            }
                        } else {
                            ret = it;
                        }
                    }
                }
            }

            bool allow_backup_probe = (!pin_ref) ||
                (heap.heap_size >= (size_t)(32ULL << 30));
            if (ret == NULL &&
                allow_backup_probe &&
                (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0)) {
                if (_backup_pin_try()) {
                    uint8_t *backup_base = mlog_backup_base();
                    uint32_t backup_woff = __atomic_load_n(
                        &heap.backup_mlog->write_offset, __ATOMIC_RELAXED);
                    if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)backup_woff) {
                        size_t backup_cap = mlog_backup_capacity();
                        if (backup_cap > (size_t)backup_woff) {
                            backup_cap = (size_t)backup_woff;
                        }
                        if (_item_addr_valid(backup_base, backup_cap, offset, NULL)) {
                            struct item *it = (struct item *)(backup_base + offset);
                            if (pin_ref || !ht_lock_free_trust_hash) {
                                if (KEY_EQ_ITEM(it, key, klen)) {
                                    ret = it;
                                }
                            } else {
                                ret = it;
                            }
                        }
                    }
                    _backup_unpin();
                }
            }

            if (pinned && (ret == NULL || !pin_ref)) {
                _entry_unpin_log(log_id);
            }
            return ret;
        }

        return NULL;
    }

    if (log_id < heap.n_log) {
        uint8_t *base = __atomic_load_n(&heap.mlogs[log_id].base, __ATOMIC_ACQUIRE);
        uint32_t woff =
            __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
        if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)woff) {
            size_t cap = _log_capacity_fast(log_id);
            if (cap > (size_t)woff) {
                cap = (size_t)woff;
            }
            if (_item_addr_valid(base, cap, offset, NULL)) {
                struct item *it = (struct item *)(base + offset);
                if (KEY_EQ_ITEM(it, key, klen)) {
                    return it;
                }
            }
        }

        if (__atomic_load_n(&heap.mlogs[log_id].gc_relocating, __ATOMIC_RELAXED) != 0) {
            if (_backup_pin_try()) {
                uint8_t *backup_base = mlog_backup_base();
                uint32_t backup_woff = __atomic_load_n(
                    &heap.backup_mlog->write_offset, __ATOMIC_RELAXED);
                if ((size_t)offset + ITEM_HDR_SIZE <= (size_t)backup_woff) {
                    size_t backup_cap = mlog_backup_capacity();
                    if (backup_cap > (size_t)backup_woff) {
                        backup_cap = (size_t)backup_woff;
                    }
                    if (_item_addr_valid(backup_base, backup_cap, offset, NULL)) {
                        struct item *it = (struct item *)(backup_base + offset);
                        if (KEY_EQ_ITEM(it, key, klen)) {
                            _backup_unpin();
                            return it;
                        }
                    }
                }
                _backup_unpin();
            }
        }
    }

    #undef KEY_EQ_ITEM
    return NULL;
}

static struct item *
_spill_get_with_hv(const char *key, uint32_t klen, uint64_t hv,
                   uint32_t *log_id, uint64_t *cas, uint32_t *offset,
                   bool pin_ref)
{
    if (!_spill_ready()) {
        return NULL;
    }
    if (_spill_items_load() == 0) {
        return NULL;
    }

    size_t buckets[4];
    uint32_t nb = _spill_bucket_candidates(hv, buckets);
    proc_time_i now = time_proc_sec();
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    for (uint32_t i = 0; i < nb; i++) {
        struct hashtable_entry *e = &spill_table[buckets[i]];
        if (_entry_snapshot(e, &e_hv, &e_log, &e_off, NULL) && e_hv == hv) {
            struct item *ret = _entry_item_match(e_log, e_off, key, klen, pin_ref);
            if (ret != NULL) {
                if (!item_is_deleted(ret)) {
                    if (log_id != NULL) {
                        *log_id = e_log;
                    }
                    if (cas != NULL) {
                        *cas = 0;
                    }
                    if (offset != NULL) {
                        *offset = e_off;
                    }
                    return ret;
                }
                if (pin_ref) {
                    _entry_unpin_log(e_log);
                }
            }
            if (!_entry_addr_valid(e_log, e_off) ||
                _entry_reclaimable(e_log, e_off, now)) {
                _entry_clear(e);
                _spill_items_dec();
            }
        }
    }

    return NULL;
}

static bool
_spill_put(uint64_t hv, uint32_t log_id, uint32_t offset)
{
    if (!_spill_ready()) {
        return false;
    }

    size_t buckets[4];
    uint32_t nb = _spill_bucket_candidates(hv, buckets);
    uint64_t e_hv[4];
    uint32_t e_log[4];
    uint32_t e_off[4];
    bool has[4];

    for (uint32_t i = 0; i < nb; i++) {
        has[i] = _entry_snapshot(&spill_table[buckets[i]], &e_hv[i], &e_log[i],
                                 &e_off[i], NULL);
    }
    for (uint32_t i = 0; i < nb; i++) {
        if (has[i] && e_hv[i] == hv) {
            _entry_store(&spill_table[buckets[i]], hv, log_id, offset);
            return true;
        }
    }
    for (uint32_t i = 0; i < nb; i++) {
        if (!has[i]) {
            _entry_store(&spill_table[buckets[i]], hv, log_id, offset);
            _spill_items_inc();
            return true;
        }
    }

    proc_time_i now = time_proc_sec();
    for (uint32_t i = 0; i < nb; i++) {
        if (has[i] &&
            (!_entry_addr_valid(e_log[i], e_off[i]) ||
             _entry_reclaimable(e_log[i], e_off[i], now))) {
            _entry_store(&spill_table[buckets[i]], hv, log_id, offset);
            return true;
        }
    }

    uint32_t victim_i = 0;
    uint64_t victim_rank = UINT64_MAX;
    for (uint32_t i = 0; i < nb; i++) {
        uint64_t rank = _entry_victim_rank(&spill_table[buckets[i]], now);
        if (rank < victim_rank) {
            victim_rank = rank;
            victim_i = i;
        } else if (rank == victim_rank) {
            /*
             * Avoid deterministic tie bias to the first candidate; this
             * reduces repeated evictions on the same slot under collision
             * bursts.
             */
            uint64_t mix = hv ^ (hv >> 17) ^ (hv << 13) ^ ((uint64_t)i << 7);
            if ((mix & 1ULL) != 0ULL) {
                victim_i = i;
            }
        }
    }
    _entry_store(&spill_table[buckets[victim_i]], hv, log_id, offset);
    return true;
}

static void
_spill_delete_by_key_hv(const char *key, uint32_t klen, uint64_t hv)
{
    if (!_spill_ready()) {
        return;
    }
    size_t buckets[4];
    uint32_t nb = _spill_bucket_candidates(hv, buckets);
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    for (uint32_t i = 0; i < nb; i++) {
        struct hashtable_entry *e = &spill_table[buckets[i]];
        if (_entry_snapshot(e, &e_hv, &e_log, &e_off, NULL) &&
            e_hv == hv &&
            _entry_key_match_addr(e_log, e_off, key, klen)) {
            _entry_clear(e);
            _spill_items_dec();
        }
    }
}

static void
_spill_delete_by_addr_hv(uint64_t hv, uint32_t log_id, uint32_t offset)
{
    if (!_spill_ready()) {
        return;
    }
    size_t buckets[4];
    uint32_t nb = _spill_bucket_candidates(hv, buckets);
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    for (uint32_t i = 0; i < nb; i++) {
        struct hashtable_entry *e = &spill_table[buckets[i]];
        if (_entry_snapshot(e, &e_hv, &e_log, &e_off, NULL) &&
            e_hv == hv &&
            e_log == log_id && e_off == offset) {
            _entry_clear(e);
            _spill_items_dec();
        }
    }
}

static bool
_force_replace_put_impl(struct item *it, uint64_t hv, uint32_t log_id,
                        uint32_t offset, bool retire_victim)
{
    ASSERT(hashtable != NULL);
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    uint32_t retire_log = EMPTY_LOG_ID;
    uint32_t retire_off = 0;
    uint64_t retire_hv = 0;
    bool retire_force = false;
    bool retire_li = false;
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    _ht_rdlock();
    _lock_two(hashtable, b1, b2);

    struct hashtable_entry *e1 = &hashtable->table[b1];
    struct hashtable_entry *e2 = &hashtable->table[b2];

    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    bool e1_has = _entry_snapshot(e1, &e_hv, &e_log, &e_off, NULL);
    uint32_t e1_log = e_log;
    uint32_t e1_off = e_off;
    if (e1_has && e_hv == hv &&
        (ht_lock_free_mode ||
         _entry_key_match_addr(e_log, e_off, item_key(it), it->klen))) {
        retire_log = e_log;
        retire_off = e_off;
        retire_hv = e_hv;
        retire_force = (e_log != log_id || e_off != offset);
        retire_li = retire_force;
        _entry_store(e1, hv, log_id, offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        bool preserved_in_spill = false;
        if (retire_force && ht_lock_free_mode && _spill_ready()) {
            preserved_in_spill = _spill_put(retire_hv, retire_log, retire_off);
        }
        if (retire_force && retire_victim) {
            _retire_entry_item(retire_log, retire_off, 0,
                               !preserved_in_spill, !preserved_in_spill);
        }
        return true;
    }

    bool e2_has = _entry_snapshot(e2, &e_hv, &e_log, &e_off, NULL);
    uint32_t e2_log = e_log;
    uint32_t e2_off = e_off;
    if (e2_has && e_hv == hv &&
        (ht_lock_free_mode ||
         _entry_key_match_addr(e_log, e_off, item_key(it), it->klen))) {
        retire_log = e_log;
        retire_off = e_off;
        retire_hv = e_hv;
        retire_force = (e_log != log_id || e_off != offset);
        retire_li = retire_force;
        _entry_store(e2, hv, log_id, offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        bool preserved_in_spill = false;
        if (retire_force && ht_lock_free_mode && _spill_ready()) {
            preserved_in_spill = _spill_put(retire_hv, retire_log, retire_off);
        }
        if (retire_force && retire_victim) {
            _retire_entry_item(retire_log, retire_off, 0,
                               !preserved_in_spill, !preserved_in_spill);
        }
        return true;
    }

    if (!e1_has) {
        _entry_store(e1, hv, log_id, offset);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }
    if (!e2_has) {
        _entry_store(e2, hv, log_id, offset);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }

    proc_time_i now = time_proc_sec();
    if (!retire_victim) {
        bool e1_reclaimable = _entry_reclaimable(e1_log, e1_off, now);
        bool e2_reclaimable = _entry_reclaimable(e2_log, e2_off, now);
        if (e1_reclaimable || e2_reclaimable) {
            struct hashtable_entry *target = e1_reclaimable ? e1 : e2;
            _entry_store(target, hv, log_id, offset);
            _unlock_two(hashtable, b1, b2);
            _ht_unlock();
            return true;
        }
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return false;
    }
    uint64_t r1 = _entry_victim_rank(e1, now);
    uint64_t r2 = _entry_victim_rank(e2, now);
    struct hashtable_entry *victim = (r1 <= r2) ? e1 : e2;
    if (_entry_snapshot(victim, &e_hv, &e_log, &e_off, NULL)) {
        retire_hv = e_hv;
        retire_log = e_log;
        retire_off = e_off;
        retire_force = true;
        retire_li = true;
    }
    _entry_store(victim, hv, log_id, offset);

    _unlock_two(hashtable, b1, b2);
    _ht_unlock();
    bool preserved_in_spill = false;
    if (retire_force && ht_lock_free_mode && _spill_ready()) {
        preserved_in_spill = _spill_put(retire_hv, retire_log, retire_off);
    }
    if (retire_force && retire_victim) {
        bool retire_now = !preserved_in_spill;
        _retire_entry_item(retire_log, retire_off, now, retire_now,
                           retire_li && retire_now);
    }
    return true;
}

static inline bool
_force_replace_put(struct item *it, uint64_t hv, uint32_t log_id, uint32_t offset)
{
    return _force_replace_put_impl(it, hv, log_id, offset, true);
}

static inline bool
_force_replace_put_no_retire(struct item *it, uint64_t hv,
                             uint32_t log_id, uint32_t offset)
{
    return _force_replace_put_impl(it, hv, log_id, offset, false);
}

static inline bool
_entry_key_match_addr(uint32_t log_id, uint32_t offset, const char *key, uint32_t klen)
{
    return _entry_item_match(log_id, offset, key, klen, false) != NULL;
}

static inline size_t
_ht_items_load(const struct hash_table *ht)
{
    return __atomic_load_n(&ht->n_items, __ATOMIC_RELAXED);
}

static inline void
_ht_items_inc(struct hash_table *ht)
{
    __atomic_add_fetch(&ht->n_items, 1, __ATOMIC_RELAXED);
}

static inline void
_ht_items_dec(struct hash_table *ht)
{
    __atomic_sub_fetch(&ht->n_items, 1, __ATOMIC_RELAXED);
}

static inline void
_lock_bucket(struct hash_table *ht, size_t idx)
{
    if (ht_lock_free_mode) {
        return;
    }
    pthread_mutex_lock(&ht->bucket_locks[idx & ht->lock_mask]);
}

static inline void
_unlock_bucket(struct hash_table *ht, size_t idx)
{
    if (ht_lock_free_mode) {
        return;
    }
    pthread_mutex_unlock(&ht->bucket_locks[idx & ht->lock_mask]);
}

static inline void
_ht_rdlock(void)
{
    if (ht_lock_free_mode) {
        return;
    }
    pthread_rwlock_rdlock(&ht_rwlock);
}

static inline void
_ht_wrlock(void)
{
    if (ht_lock_free_mode) {
        return;
    }
    pthread_rwlock_wrlock(&ht_rwlock);
}

static inline void
_ht_unlock(void)
{
    if (ht_lock_free_mode) {
        return;
    }
    pthread_rwlock_unlock(&ht_rwlock);
}

static inline bool
_ht_should_lock_free(void)
{
    if (mlog_options == NULL) {
        return false;
    }
    /*
     * Keep hashtable on lock-free path for replay as well; MT safety is
     * guarded by per-entry validation/pin checks in get/put/retire paths.
     */
    return true;
}

static inline uint32_t
_ht_lock_free_mt_min_power(void)
{
    if (mlog_options == NULL) {
        return 0u;
    }

    uint32_t n_thread = option_uint(&mlog_options->n_thread);
    if (n_thread <= 1u) {
        return 0u;
    }

    uint32_t min_power = 20u;
    if (heap.heap_size <= (size_t)(1ULL << 30)) {
        min_power = 20u;
    } else if (heap.heap_size <= (size_t)(2ULL << 30)) {
        min_power = 21u;
    } else if (heap.heap_size <= (size_t)(8ULL << 30)) {
        min_power = 22u;
    } else if (heap.heap_size <= (size_t)(32ULL << 30)) {
        min_power = 24u;
    } else {
        min_power = 25u;
    }

    if (n_thread >= 8u && min_power < HT_MAX_POWER) {
        min_power++;
    }
    if (min_power > HT_MAX_POWER) {
        min_power = HT_MAX_POWER;
    }
    return min_power;
}

static inline void
_lock_two(struct hash_table *ht, size_t a, size_t b)
{
    size_t la = a & ht->lock_mask;
    size_t lb = b & ht->lock_mask;

    if (la == lb) {
        _lock_bucket(ht, la);
        return;
    }

    if (la < lb) {
        _lock_bucket(ht, la);
        _lock_bucket(ht, lb);
    } else {
        _lock_bucket(ht, lb);
        _lock_bucket(ht, la);
    }
}

static inline void
_unlock_two(struct hash_table *ht, size_t a, size_t b)
{
    size_t la = a & ht->lock_mask;
    size_t lb = b & ht->lock_mask;

    if (la == lb) {
        _unlock_bucket(ht, la);
        return;
    }

    _unlock_bucket(ht, la);
    _unlock_bucket(ht, lb);
}

static bool
_rehash_put(struct hash_table *ht, uint64_t hv, uint32_t log_id,
        uint32_t offset)
{
    uint64_t orig_hv = hv;
    uint32_t orig_log = log_id;
    uint32_t orig_off = offset;
    size_t mask = ht->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    struct hashtable_entry *e1 = &ht->table[b1];
    if (!_entry_snapshot_plain(e1, &hv, &log_id, &offset)) {
        _entry_store_plain(e1, orig_hv, orig_log, orig_off);
        return true;
    }

    struct hashtable_entry *e2 = &ht->table[b2];
    if (!_entry_snapshot_plain(e2, &hv, &log_id, &offset)) {
        _entry_store_plain(e2, orig_hv, orig_log, orig_off);
        return true;
    }

    struct hashtable_entry cur;
    _entry_store_plain(&cur, orig_hv, orig_log, orig_off);
    size_t idx = ((hv >> 63) & 1ULL) ? b2 : b1;

    for (uint32_t kick = 0; kick < MAX_KICKS * 4; kick++) {
        struct hashtable_entry *slot = &ht->table[idx];
        if (!_entry_snapshot_plain(slot, &hv, &log_id, &offset)) {
            uint64_t cur_hv;
            uint32_t cur_log;
            uint32_t cur_off;
            _entry_unpack(cur.packed, &cur_hv, &cur_log, &cur_off);
            _entry_store_plain(slot, cur_hv, cur_log, cur_off);
            return true;
        }

        __uint128_t packed = _entry_load_plain(slot);
        struct hashtable_entry victim = {.packed = packed};
        {
            uint64_t cur_hv;
            uint32_t cur_log;
            uint32_t cur_off;
            _entry_unpack(cur.packed, &cur_hv, &cur_log, &cur_off);
            _entry_store_plain(slot, cur_hv, cur_log, cur_off);
        }

        _entry_unpack(victim.packed, &hv, &log_id, &offset);
        size_t v_b1 = _bucket_1(hv, mask);
        size_t v_b2 = _bucket_2(hv, mask);
        if (v_b1 == v_b2) {
            v_b2 = (v_b1 + 1) & mask;
        }
        idx = (idx == v_b1) ? v_b2 : v_b1;
        cur = victim;
    }

    return false;
}

static void
hashtable_resize(uint32_t new_power)
{
    if (new_power > 28) {
        log_warn("hashtable resize capped at power=28, requested=%u", new_power);
        return;
    }

    while (new_power <= 28) {
        size_t new_buckets = 1UL << new_power;
        struct hashtable_entry *new_table =
            cc_alloc(new_buckets * sizeof(struct hashtable_entry));
        if (new_table == NULL) {
            return;
        }
        _ht_advise_hugepage(new_table,
                            new_buckets * sizeof(struct hashtable_entry));
        for (size_t i = 0; i < new_buckets; i++) {
            _entry_clear_plain(&new_table[i]);
        }

        struct hashtable_entry *old_table = NULL;
        size_t old_buckets = 0;
        size_t new_items = 0;
        bool done = false;

        _ht_wrlock();
        if (hashtable == NULL) {
            _ht_unlock();
            cc_free(new_table);
            return;
        }

        if (new_power <= hashtable->hash_power) {
            _ht_unlock();
            cc_free(new_table);
            return;
        }

        struct hash_table new_ht = *hashtable;
        new_ht.table = new_table;
        new_ht.n_buckets = new_buckets;
        new_ht.hash_power = new_power;
        new_ht.n_items = 0;

        bool ok = true;
        for (size_t i = 0; i < hashtable->n_buckets; i++) {
            uint64_t hv;
            uint32_t log_id;
            uint32_t offset;
            if (!_entry_snapshot(&hashtable->table[i], &hv, &log_id, &offset, NULL)) {
                continue;
            }
            if (log_id >= heap.n_log ||
                !_entry_addr_valid(log_id, offset)) {
                continue;
            }
            if (!_rehash_put(&new_ht, hv, log_id, offset)) {
                ok = false;
                break;
            }
            new_ht.n_items++;
        }

        if (ok) {
            old_table = hashtable->table;
            old_buckets = hashtable->n_buckets;
            hashtable->table = new_table;
            hashtable->n_buckets = new_buckets;
            hashtable->hash_power = new_power;
            hashtable->n_items = new_ht.n_items;
            new_items = new_ht.n_items;
            done = true;
        }
        _ht_unlock();

        if (done) {
            cc_free(old_table);
            log_info("hashtable resized to power=%u buckets=%zu items=%zu old_buckets=%zu",
                     new_power, new_buckets, new_items, old_buckets);
            return;
        }

        cc_free(new_table);
        log_warn("hashtable resize failed at power=%u, retry with power=%u",
                 new_power, new_power + 1);
        new_power++;
    }
}

void
hashtable_setup(const uint32_t hash_power)
{
    if (hashtable != NULL) {
        return;
    }

    uint32_t n_thread = 0u;
    if (mlog_options != NULL) {
        n_thread = option_uint(&mlog_options->n_thread);
    }

    ht_lock_free_mode = _ht_should_lock_free();
    ht_no_gc_fast_mode = ht_lock_free_mode && mlog_effective_no_gc_fast();
    ht_single_front_fast_put =
        ht_lock_free_mode &&
        n_thread <= 1u;
    ht_lock_free_collision_reclaim = ht_lock_free_mode;
    struct hash_table *ht = cc_calloc(1, sizeof(*ht));
    if (ht == NULL) {
        log_crit("hash table alloc failed: %s", strerror(errno));
        exit(EX_CONFIG);
    }

    uint32_t init_power = hash_power;
    uint32_t requested_power = init_power;
    (void)requested_power;
    /*
     * Respect configured hash power by default. Earlier aggressive auto-raise
     * hurt startup locality on large heaps; keep only minimal safety clamps.
     */
    if (init_power > HT_MAX_POWER) {
        init_power = HT_MAX_POWER;
    }
    if (n_thread <= 1u &&
        init_power > HT_SINGLE_THREAD_INIT_POWER_CAP) {
        init_power = HT_SINGLE_THREAD_INIT_POWER_CAP;
    }
    if (ht_lock_free_mode &&
        n_thread <= 1u &&
        heap.heap_size >= (size_t)(4ULL << 30) &&
        heap.heap_size < (size_t)(8ULL << 30) &&
        init_power < 25u) {
        /*
         * Mid-large single-thread runs are sensitive to global resize pauses;
         * start larger to avoid long tail stalls from hash-table growth.
         */
        init_power = 25u;
    }
    if (ht_lock_free_mode) {
        uint32_t mt_min_power = _ht_lock_free_mt_min_power();
        if (mt_min_power != 0u && init_power < mt_min_power) {
            init_power = mt_min_power;
        }
    }
    ht->n_buckets = 1UL << init_power;
    ht->n_items = 0;
    ht->hash_power = init_power;
    ht->table = cc_calloc(ht->n_buckets, sizeof(struct hashtable_entry));
    if (ht->table == NULL) {
        log_crit("hash table buckets alloc failed: %s", strerror(errno));
        exit(EX_CONFIG);
    }
    _ht_advise_hugepage(ht->table,
                        ht->n_buckets * sizeof(struct hashtable_entry));

    ht->n_locks = _lock_count_for_buckets(ht->n_buckets);
    ht->lock_mask = ht->n_locks - 1;
    ht->bucket_locks = cc_calloc(ht->n_locks, sizeof(pthread_mutex_t));
    if (ht->bucket_locks == NULL) {
        log_crit("hash table locks alloc failed: %s", strerror(errno));
        exit(EX_CONFIG);
    }

    for (size_t i = 0; i < ht->n_buckets; i++) {
        _entry_clear_plain(&ht->table[i]);
    }
    for (size_t i = 0; i < ht->n_locks; i++) {
        pthread_mutex_init(&ht->bucket_locks[i], NULL);
    }

    spill_table = NULL;
    spill_n_buckets = 0;
    spill_mask = 0;
    spill_items = 0;
    ht_admit_bits = NULL;
    ht_admit_nbits = 0;
    ht_admit_mask = 0;
    ht_admit_set_bits = 0;
    ht_admit_reset_threshold = 0;
    ht_admit_resetting = 0;
    ht_pressure_hot_cur = NULL;
    ht_pressure_hot_prev = NULL;
    ht_pressure_hot_nbits = 0;
    ht_pressure_hot_mask = 0;
    ht_pressure_hot_mark_count = 0;
    ht_pressure_hot_rotating = 0;
    ht_pressure_hot_enabled = 0;
    ht_pressure_scan_cursor_primary = 0;
    ht_pressure_scan_cursor_spill = 0;
    ht_pressure_hot_active_until = 0;
    ht_pressure_victim_cache_primary = NULL;
    ht_pressure_victim_cache_spill = NULL;

    if (ht_lock_free_mode &&
        HT_SPILL_ENABLE &&
        heap.heap_size >= (size_t)HT_SPILL_MIN_HEAP_BYTES) {
        uint32_t spill_power = init_power;
        if (heap.heap_size <= (size_t)(2ULL << 30)) {
            spill_power = (spill_power > 4u) ? (spill_power - 4u) : spill_power;
        } else if (heap.heap_size <= (size_t)(8ULL << 30)) {
            spill_power = (spill_power > 3u) ? (spill_power - 3u) : spill_power;
        } else if (heap.heap_size <= (size_t)(32ULL << 30)) {
            spill_power = (spill_power > 2u) ? (spill_power - 2u) : spill_power;
        }
        if (spill_power < HT_SPILL_MIN_POWER) {
            spill_power = HT_SPILL_MIN_POWER;
        }
        if (spill_power > HT_SPILL_MAX_POWER) {
            spill_power = HT_SPILL_MAX_POWER;
        }

        spill_n_buckets = (size_t)1ULL << spill_power;
        spill_mask = spill_n_buckets - 1;
        spill_table = cc_calloc(spill_n_buckets, sizeof(struct hashtable_entry));
        if (spill_table != NULL) {
            _ht_advise_hugepage(spill_table,
                                spill_n_buckets * sizeof(struct hashtable_entry));
            for (size_t i = 0; i < spill_n_buckets; i++) {
                _entry_clear_plain(&spill_table[i]);
            }
            spill_items = 0;
        } else {
            spill_n_buckets = 0;
            spill_mask = 0;
            spill_items = 0;
        }
    }
    if (ht_lock_free_mode && HT_ADMIT_ENABLE) {
        uint32_t bit_pow = HT_ADMIT_BITS_POW;
        if (bit_pow > init_power) {
            bit_pow = init_power;
        }
        if (bit_pow >= 8u) {
            ht_admit_nbits = (size_t)1ULL << bit_pow;
            ht_admit_mask = ht_admit_nbits - 1;
            size_t nbytes = ht_admit_nbits >> 3;
            ht_admit_bits = cc_calloc(nbytes, sizeof(uint8_t));
            if (ht_admit_bits == NULL) {
                ht_admit_nbits = 0;
                ht_admit_mask = 0;
                ht_admit_set_bits = 0;
                ht_admit_reset_threshold = 0;
                ht_admit_resetting = 0;
            } else {
                ht_admit_set_bits = 0;
                ht_admit_resetting = 0;
                ht_admit_reset_threshold = ht_admit_nbits >> 1; /* 50% default */
                if (ht_admit_reset_threshold == 0) {
                    ht_admit_reset_threshold = 1;
                }
            }
        }
    }

    {
        uint32_t hot_pow = init_power;
        if (hot_pow > HT_PRESSURE_HOT_BITS_POW) {
            hot_pow = HT_PRESSURE_HOT_BITS_POW;
        }
        if (hot_pow < HT_PRESSURE_HOT_MIN_BITS_POW) {
            hot_pow = HT_PRESSURE_HOT_MIN_BITS_POW;
        }
        size_t nbits = (size_t)1ULL << hot_pow;
        size_t nbytes = nbits >> 3;
        ht_pressure_hot_cur = cc_calloc(nbytes, sizeof(uint8_t));
        ht_pressure_hot_prev = cc_calloc(nbytes, sizeof(uint8_t));
        if (ht_pressure_hot_cur != NULL && ht_pressure_hot_prev != NULL) {
            ht_pressure_hot_nbits = nbits;
            ht_pressure_hot_mask = nbits - 1;
            ht_pressure_hot_mark_count = 0;
            ht_pressure_hot_rotating = 0;
        } else {
            if (ht_pressure_hot_cur != NULL) {
                cc_free(ht_pressure_hot_cur);
                ht_pressure_hot_cur = NULL;
            }
            if (ht_pressure_hot_prev != NULL) {
                cc_free(ht_pressure_hot_prev);
                ht_pressure_hot_prev = NULL;
            }
            ht_pressure_hot_nbits = 0;
            ht_pressure_hot_mask = 0;
        }
    }

    ht_pressure_victim_cache_primary =
        cc_calloc(HT_PRESSURE_VICTIM_CACHE_CAP,
                  sizeof(*ht_pressure_victim_cache_primary));
    ht_pressure_victim_cache_spill =
        cc_calloc(HT_PRESSURE_VICTIM_CACHE_CAP,
                  sizeof(*ht_pressure_victim_cache_spill));
    if (ht_pressure_victim_cache_primary == NULL ||
        ht_pressure_victim_cache_spill == NULL) {
        if (ht_pressure_victim_cache_primary != NULL) {
            cc_free(ht_pressure_victim_cache_primary);
            ht_pressure_victim_cache_primary = NULL;
        }
        if (ht_pressure_victim_cache_spill != NULL) {
            cc_free(ht_pressure_victim_cache_spill);
            ht_pressure_victim_cache_spill = NULL;
        }
    }

    hashtable = ht;

    if (ht_lock_free_mode) {
        log_info("hashtable lock-free mode enabled, buckets=%zu hash_power=%u (requested=%u)",
                 ht->n_buckets, init_power, requested_power);
    } else {
        log_info("hashtable lock stripes=%zu buckets=%zu hash_power=%u (requested=%u)",
                 ht->n_locks, ht->n_buckets, init_power, hash_power);
    }
}

bool
hashtable_lock_free_mode(void)
{
    return ht_lock_free_mode;
}

void
hashtable_teardown(void)
{
    if (hashtable == NULL) {
        return;
    }
    _ht_wrlock();

    for (size_t i = 0; i < hashtable->n_locks; i++) {
        pthread_mutex_destroy(&hashtable->bucket_locks[i]);
    }

    cc_free(hashtable->bucket_locks);
    cc_free(hashtable->table);
    cc_free(hashtable);
    if (spill_table != NULL) {
        cc_free(spill_table);
    }
    if (ht_admit_bits != NULL) {
        cc_free(ht_admit_bits);
    }
    if (ht_pressure_hot_cur != NULL) {
        cc_free(ht_pressure_hot_cur);
    }
    if (ht_pressure_hot_prev != NULL) {
        cc_free(ht_pressure_hot_prev);
    }
    if (ht_pressure_victim_cache_primary != NULL) {
        cc_free(ht_pressure_victim_cache_primary);
    }
    if (ht_pressure_victim_cache_spill != NULL) {
        cc_free(ht_pressure_victim_cache_spill);
    }
    spill_table = NULL;
    spill_n_buckets = 0;
    spill_mask = 0;
    spill_items = 0;
    ht_admit_bits = NULL;
    ht_admit_nbits = 0;
    ht_admit_mask = 0;
    ht_admit_set_bits = 0;
    ht_admit_reset_threshold = 0;
    ht_admit_resetting = 0;
    ht_pressure_hot_cur = NULL;
    ht_pressure_hot_prev = NULL;
    ht_pressure_hot_nbits = 0;
    ht_pressure_hot_mask = 0;
    ht_pressure_hot_mark_count = 0;
    ht_pressure_hot_rotating = 0;
    ht_pressure_hot_enabled = 0;
    ht_pressure_scan_cursor_primary = 0;
    ht_pressure_scan_cursor_spill = 0;
    ht_pressure_hot_active_until = 0;
    ht_pressure_victim_cache_primary = NULL;
    ht_pressure_victim_cache_spill = NULL;
    hashtable = NULL;
    _ht_unlock();
    ht_lock_free_mode = false;
    ht_single_front_fast_put = false;
}

static bool
_hashtable_put_with_hv(struct item *it, uint64_t log_id, uint64_t offset,
        uint64_t hv)
{
#if TRACE_BOX_LATENCY
    uint64_t started_ns = trace_box_now_ns();
#endif
    ASSERT(hashtable != NULL);
    if (it == NULL) {
#if TRACE_BOX_LATENCY
        trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_SET, started_ns);
#endif
        return false;
    }

    if (ht_single_front_fast_put &&
        _single_front_try_put_fast(it, log_id, offset, hv)) {
#if TRACE_BOX_LATENCY
        trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_SET, started_ns);
#endif
        return true;
    }

    bool ret = _hashtable_put_with_hv_slow(it, log_id, offset, hv);
#if TRACE_BOX_LATENCY
    trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_SET, started_ns);
#endif
    return ret;
}

static bool
__attribute__((noinline))
_hashtable_put_with_hv_slow(struct item *it, uint64_t log_id, uint64_t offset,
        uint64_t hv)
{
    bool sampled = false;
    uint64_t sample_started_ns = 0;

    uint32_t retry_on_fail = 0;

retry:
    bool lock_free = ht_lock_free_mode;
    bool do_reclaim_probe = !lock_free;
    _ht_rdlock();
    size_t items = 0;
    double load = 0.0;
    size_t n_buckets = hashtable->n_buckets;
    items = _ht_items_load(hashtable);
    if (!lock_free && n_buckets > 0) {
        load = (double)items / (double)n_buckets;
    }
    if (lock_free && ht_lock_free_collision_reclaim) {
        do_reclaim_probe =
            ((uint64_t)items * 100ULL >=
             (uint64_t)n_buckets * _ht_lock_free_reclaim_probe_min_load_pct());
    }
    if (n_buckets > 0) {
        uint32_t max_load_pct =
            lock_free ? _ht_lock_free_max_load_pct() : HT_MAX_LOAD_PCT;
        if ((uint64_t)items * 100ULL >
            (uint64_t)n_buckets * max_load_pct) {
            uint32_t prev_power = hashtable->hash_power;
            uint32_t next_power =
                _target_power_for_items(items + 1, prev_power + 1);
            /*
             * In lock-free front-path mode keep growth gradual to avoid
             * over-shooting with a single large resize.
             */
            if (lock_free && next_power > (prev_power + 1)) {
                next_power = prev_power + 1;
            }
            _ht_unlock();
            hashtable_resize(next_power);
            if (hashtable != NULL && hashtable->hash_power != prev_power) {
                goto retry;
            }
            _ht_rdlock();
        }
    }

    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    _lock_two(hashtable, b1, b2);
    struct hashtable_entry *e1 = &hashtable->table[b1];
    struct hashtable_entry *e2 = &hashtable->table[b2];

    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    uint32_t retire_log = EMPTY_LOG_ID;
    uint32_t retire_off = 0;
    bool retire_force = false;
    bool retire_li = false;

    bool e1_has = _entry_snapshot(e1, &e_hv, &e_log, &e_off, NULL);
    if (e1_has) {
        if (e_hv == hv &&
            (lock_free ||
             _entry_key_match_addr(e_log, e_off, item_key(it), it->klen))) {
            retire_log = e_log;
            retire_off = e_off;
            retire_force = (e_log != (uint32_t)log_id || e_off != (uint32_t)offset);
            retire_li = retire_force;
            _entry_store(e1, hv, (uint32_t)log_id, (uint32_t)offset);
            HT_FASTPATH_PUT_INC(ht_put_update_b1);
            _unlock_two(hashtable, b1, b2);
            _ht_unlock();
            if (retire_force) {
                _retire_entry_item(retire_log, retire_off, 0, true, true);
            }
            _ht_put_sample_commit(sampled, sample_started_ns);
            return true;
        }
    }

    bool e2_has = _entry_snapshot(e2, &e_hv, &e_log, &e_off, NULL);
    if (e2_has) {
        if (e_hv == hv &&
            (lock_free ||
             _entry_key_match_addr(e_log, e_off, item_key(it), it->klen))) {
            retire_log = e_log;
            retire_off = e_off;
            retire_force = (e_log != (uint32_t)log_id || e_off != (uint32_t)offset);
            retire_li = retire_force;
            _entry_store(e2, hv, (uint32_t)log_id, (uint32_t)offset);
            HT_FASTPATH_PUT_INC(ht_put_update_b2);
            _unlock_two(hashtable, b1, b2);
            _ht_unlock();
            if (retire_force) {
                _retire_entry_item(retire_log, retire_off, 0, true, true);
            }
            _ht_put_sample_commit(sampled, sample_started_ns);
            return true;
        }
    }

    if (lock_free &&
        !ht_admit_bypass &&
        heap.heap_size <= (size_t)HT_ADMIT_MAX_HEAP_BYTES &&
        load >= HT_ADMIT_MIN_LOAD &&
        !_ht_admit_allow(hv)) {
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        if (_spill_put(hv, (uint32_t)log_id, (uint32_t)offset)) {
            _ht_put_sample_commit(sampled, sample_started_ns);
            return true;
        }
        _ht_put_sample_commit(sampled, sample_started_ns);
        return false;
    }

    if (!e1_has) {
        _entry_store(e1, hv, (uint32_t)log_id, (uint32_t)offset);
        HT_FASTPATH_PUT_INC(ht_put_insert_b1);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        _ht_put_sample_commit(sampled, sample_started_ns);
        return true;
    }

    /*
     * Reclaim stale/deleted entries only on collision path; this keeps the
     * common put path cheaper while still recovering buckets under pressure.
     */
    proc_time_i now = do_reclaim_probe ? time_proc_sec() : 0;
    if (do_reclaim_probe && e1_has) {
        uint64_t s_hv;
        uint32_t s_log;
        uint32_t s_off;
        bool s_has = _entry_snapshot(e1, &s_hv, &s_log, &s_off, NULL);
        if (!s_has) {
            e1_has = false;
        } else if (!_entry_addr_valid(s_log, s_off) ||
                   _entry_reclaimable(s_log, s_off, now)) {
            retire_log = s_log;
            retire_off = s_off;
            retire_force = false;
            retire_li = true;
            _entry_clear(e1);
            _ht_items_dec(hashtable);
            e1_has = false;
        }
    }
    if (!e1_has) {
        _entry_store(e1, hv, (uint32_t)log_id, (uint32_t)offset);
        HT_FASTPATH_PUT_INC(ht_put_insert_b1);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        if (retire_li && retire_log != EMPTY_LOG_ID) {
            _retire_entry_item(retire_log, retire_off, now, retire_force, true);
        }
        _ht_put_sample_commit(sampled, sample_started_ns);
        return true;
    }

    if (do_reclaim_probe && e2_has) {
        uint64_t s_hv;
        uint32_t s_log;
        uint32_t s_off;
        bool s_has = _entry_snapshot(e2, &s_hv, &s_log, &s_off, NULL);
        if (!s_has) {
            e2_has = false;
        } else if (!_entry_addr_valid(s_log, s_off) ||
                   _entry_reclaimable(s_log, s_off, now)) {
            retire_log = s_log;
            retire_off = s_off;
            retire_force = false;
            retire_li = true;
            _entry_clear(e2);
            _ht_items_dec(hashtable);
            e2_has = false;
        }
    }
    if (!e2_has) {
        _entry_store(e2, hv, (uint32_t)log_id, (uint32_t)offset);
        HT_FASTPATH_PUT_INC(ht_put_insert_b2);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        if (retire_li && retire_log != EMPTY_LOG_ID) {
            _retire_entry_item(retire_log, retire_off, now, retire_force, true);
        }
        _ht_put_sample_commit(sampled, sample_started_ns);
        return true;
    }

    if (lock_free &&
        HT_COLLISION_SPILL_ENABLE &&
        _spill_ready() &&
        heap.heap_size >= (size_t)HT_COLLISION_SPILL_MIN_HEAP_BYTES &&
        _ht_collision_spill_enabled() &&
        (uint64_t)items * 100ULL >=
            (uint64_t)hashtable->n_buckets * HT_COLLISION_SPILL_MIN_LOAD_PCT) {
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        if (_spill_put(hv, (uint32_t)log_id, (uint32_t)offset)) {
            _ht_put_sample_commit(sampled, sample_started_ns);
            return true;
        }
        goto retry;
    }

    if (lock_free &&
        HT_COLLISION_ADMIT_ENABLE &&
        heap.heap_size >= (size_t)HT_COLLISION_ADMIT_MIN_HEAP_BYTES &&
        load >= HT_COLLISION_ADMIT_MIN_LOAD) {
        uint64_t mix = hv ^ (hv >> 33) ^ (hv >> 17);
        if ((mix & HT_COLLISION_ADMIT_KEEP_MASK) != 0) {
            _unlock_two(hashtable, b1, b2);
            _ht_unlock();
            _ht_put_sample_commit(sampled, sample_started_ns);
            return false;
        }
    }

    if (lock_free &&
        HT_LOCK_FREE_DIRECT_REPLACE_ENABLE &&
        _spill_ready() &&
        heap.heap_size >= (size_t)HT_LOCK_FREE_DIRECT_REPLACE_MIN_HEAP_BYTES &&
        (uint64_t)items * 100ULL >=
            (uint64_t)hashtable->n_buckets *
                HT_LOCK_FREE_DIRECT_REPLACE_MIN_LOAD_PCT) {
        uint64_t v1_hv = 0, v2_hv = 0;
        uint32_t v1_log = EMPTY_LOG_ID, v1_off = 0;
        uint32_t v2_log = EMPTY_LOG_ID, v2_off = 0;
        bool v1_has = _entry_snapshot(e1, &v1_hv, &v1_log, &v1_off, NULL);
        bool v2_has = _entry_snapshot(e2, &v2_hv, &v2_log, &v2_off, NULL);

        struct hashtable_entry *victim = e1;
        uint64_t victim_hv = v1_hv;
        uint32_t victim_log = v1_log;
        uint32_t victim_off = v1_off;
        bool victim_has = v1_has;

        if (!v1_has && v2_has) {
            victim = e2;
            victim_hv = v2_hv;
            victim_log = v2_log;
            victim_off = v2_off;
            victim_has = true;
        } else if (v2_has) {
            uint64_t r1 = _entry_victim_rank(e1, now);
            uint64_t r2 = _entry_victim_rank(e2, now);
            if (r2 < r1 || (r2 == r1 && ((hv >> 1) & 0x1ULL) != 0)) {
                victim = e2;
                victim_hv = v2_hv;
                victim_log = v2_log;
                victim_off = v2_off;
                victim_has = true;
            }
        }

        _entry_store(victim, hv, (uint32_t)log_id, (uint32_t)offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();

        bool preserved = false;
        if (victim_has && victim_log != EMPTY_LOG_ID) {
            preserved = _spill_put(victim_hv, victim_log, victim_off);
            if (!preserved) {
                _retire_entry_item(victim_log, victim_off, now, true, true);
            }
        }
        _ht_put_sample_commit(sampled, sample_started_ns);
        return true;
    }

    _unlock_two(hashtable, b1, b2);

    bool cuckoo_locked = false;
    if (pthread_mutex_trylock(&cuckoo_lock) == 0) {
        cuckoo_locked = true;
    } else {
        if (!lock_free &&
            load >= HT_CUCKOO_BUSY_FORCE_REPLACE_MIN_LOAD &&
            retry_on_fail >= HT_CUCKOO_BUSY_FORCE_REPLACE_RETRY) {
            _ht_unlock();
            if (_force_replace_put(it, hv, (uint32_t)log_id, (uint32_t)offset)) {
                _ht_put_sample_commit(sampled, sample_started_ns);
                return true;
            }
            if (retry_on_fail < HT_HIGH_LOAD_RETRY_MAX) {
                retry_on_fail++;
                if ((retry_on_fail % HT_CUCKOO_BUSY_YIELD_EVERY) == 0u) {
                    sched_yield();
                }
                goto retry;
            }
            _ht_put_sample_commit(sampled, sample_started_ns);
            return false;
        }
        if (retry_on_fail < HT_CUCKOO_BUSY_RETRY_MAX) {
            retry_on_fail++;
            _ht_unlock();
            if ((retry_on_fail % HT_CUCKOO_BUSY_YIELD_EVERY) == 0u) {
                sched_yield();
            }
            goto retry;
        }
        pthread_mutex_lock(&cuckoo_lock);
        cuckoo_locked = true;
    }
    HT_FASTPATH_PUT_INC(ht_put_cuckoo_path);

    if (lock_free) {
        items = _ht_items_load(hashtable);
    } else {
        items = _ht_items_load(hashtable);
        load = hashtable->n_buckets ?
            (double)items / (double)hashtable->n_buckets : 0.0;
    }

    struct hashtable_entry cur;
    _entry_store(&cur, hv, (uint32_t)log_id, (uint32_t)offset);
    size_t idx = b1;
    uint32_t kick_limit = MAX_KICKS;
    if (lock_free) {
        if ((uint64_t)items * 100ULL <
            (uint64_t)hashtable->n_buckets * 80ULL) {
            kick_limit = MAX_KICKS >> 1;
        } else {
            kick_limit = MAX_KICKS;
        }
    } else {
        if (load < 0.70) {
            kick_limit = MAX_KICKS >> 2;
        } else if (load < 0.85) {
            kick_limit = MAX_KICKS >> 1;
        }
    }
    if (kick_limit == 0) {
        kick_limit = 1;
    }
    if (retry_on_fail >= (HT_HIGH_LOAD_RETRY_MAX >> 1)) {
        kick_limit = MAX_KICKS;
    }

    for (uint32_t kick = 0; kick < kick_limit; kick++) {
        _lock_bucket(hashtable, idx);

        struct hashtable_entry *slot = &hashtable->table[idx];
        bool has_entry = _entry_snapshot(slot, &e_hv, &e_log, &e_off, NULL);
        bool reclaimable = false;
        if (do_reclaim_probe && has_entry) {
            reclaimable = (!_entry_addr_valid(e_log, e_off) ||
                           _entry_reclaimable(e_log, e_off, now));
        }
        if (!has_entry || reclaimable) {
            uint64_t cur_hv;
            uint32_t cur_log;
            uint32_t cur_off;
            _entry_unpack(cur.packed, &cur_hv, &cur_log, &cur_off);
            uint32_t kick_retire_log = reclaimable ? e_log : EMPTY_LOG_ID;
            uint32_t kick_retire_off = reclaimable ? e_off : 0;
            if (reclaimable) {
                _ht_items_dec(hashtable);
            }
            _entry_store(slot, cur_hv, cur_log, cur_off);
            if (!has_entry || reclaimable) {
                _ht_items_inc(hashtable);
            }
            uint64_t steps = (uint64_t)kick + 1;
            (void)steps;
            _unlock_bucket(hashtable, idx);
            if (cuckoo_locked) {
                pthread_mutex_unlock(&cuckoo_lock);
            }
            _ht_unlock();
            if (kick_retire_log != EMPTY_LOG_ID) {
                _retire_entry_item(kick_retire_log, kick_retire_off, now, false, true);
            }
            _ht_put_sample_commit(sampled, sample_started_ns);
            return true;
        }

        __uint128_t packed = _entry_load(slot);
        struct hashtable_entry victim = {.packed = packed};
        {
            uint64_t cur_hv;
            uint32_t cur_log;
            uint32_t cur_off;
            _entry_unpack(cur.packed, &cur_hv, &cur_log, &cur_off);
            _entry_store(slot, cur_hv, cur_log, cur_off);
        }
        _unlock_bucket(hashtable, idx);

        _entry_unpack(victim.packed, &e_hv, &e_log, &e_off);

        size_t v_b1 = _bucket_1(e_hv, mask);
        size_t v_b2 = _bucket_2(e_hv, mask);
        if (v_b1 == v_b2) {
            v_b2 = (v_b1 + 1) & mask;
        }
        idx = (idx == v_b1) ? v_b2 : v_b1;
        cur = victim;
    }

    uint64_t fail = 0;
    items = _ht_items_load(hashtable);
    if (!lock_free) {
        load = hashtable->n_buckets ?
            (double)items / (double)hashtable->n_buckets : 0.0;
    }
    uint32_t cur_power = hashtable->hash_power;
    uint32_t next_power = _target_power_for_items(items + 1, cur_power + 1);
    if ((fail % 1000000ULL) == 1) {
        log_warn("hashtable insert failed: cnt=%" PRIu64
                 " load=%.4f buckets=%zu items=%zu",
                 fail,
                 load,
                 hashtable->n_buckets, items);
    }
    if (cuckoo_locked) {
        pthread_mutex_unlock(&cuckoo_lock);
    }
    _ht_unlock();

    /*
     * Low-load failures are usually transient (races/reordering around concurrent
     * updates). Retry a few times before paying the global resize pause.
     */
    uint32_t retry_budget;
    if (lock_free) {
        retry_budget = HT_LOCK_FREE_FAIL_RETRY_MAX;
    } else {
        retry_budget = (load < 0.70) ? HT_LOW_LOAD_RETRY_MAX : HT_HIGH_LOAD_RETRY_MAX;
    }
    if (retry_on_fail < retry_budget) {
        retry_on_fail++;
        if (!lock_free && (retry_on_fail % 8u) == 0u) {
            sched_yield();
        }
        goto retry;
    }

    bool allow_resize_after_fail = false;
    if (cur_power < HT_MAX_POWER) {
        if (!lock_free && load >= 0.70) {
            allow_resize_after_fail = true;
        } else if (lock_free &&
                   (uint64_t)items * 100ULL >=
                       (uint64_t)hashtable->n_buckets *
                           HT_LOCK_FREE_FAIL_RESIZE_MIN_LOAD_PCT) {
            allow_resize_after_fail = true;
            if (next_power <= cur_power) {
                next_power = cur_power + 1;
            }
        }
    }

    if (!allow_resize_after_fail) {
        if (lock_free) {
            if (_ht_collision_spill_enabled() &&
                _spill_put(hv, (uint32_t)log_id, (uint32_t)offset)) {
                _ht_put_sample_commit(sampled, sample_started_ns);
                return true;
            }
            if (_force_replace_put(it, hv, (uint32_t)log_id, (uint32_t)offset)) {
                _ht_put_sample_commit(sampled, sample_started_ns);
                return true;
            }
            _ht_put_sample_commit(sampled, sample_started_ns);
            return false;
        }
        if (_force_replace_put(it, hv, (uint32_t)log_id, (uint32_t)offset)) {
            _ht_put_sample_commit(sampled, sample_started_ns);
            return true;
        }
        _ht_put_sample_commit(sampled, sample_started_ns);
        return false;
    }

    if (next_power > HT_MAX_POWER) {
        next_power = HT_MAX_POWER;
    }
    if (next_power > cur_power) {
        hashtable_resize(next_power);
    }
    if (retry_on_fail < HT_HIGH_LOAD_RETRY_MAX) {
        retry_on_fail++;
        goto retry;
    }

    _ht_put_sample_commit(sampled, sample_started_ns);
    return false;
}

static bool
_single_front_try_put_fast(struct item *it, uint64_t log_id, uint64_t offset,
                           uint64_t hv)
{
    (void)it;
    if (hashtable == NULL || hashtable->n_buckets == 0) {
        return false;
    }

    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    struct hashtable_entry *e1 = &hashtable->table[b1];
    struct hashtable_entry *e2 = &hashtable->table[b2];
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    uint32_t e1_log = EMPTY_LOG_ID;
    uint32_t e1_off = 0;
    uint32_t e2_log = EMPTY_LOG_ID;
    uint32_t e2_off = 0;

    __uint128_t raw1 = 0;
    bool e1_has;
    bool relaxed_plain_snapshot =
        (__atomic_load_n(&heap.mlog_in_GC, __ATOMIC_RELAXED) == UINT32_MAX);
    if (relaxed_plain_snapshot) {
        e1_has = _entry_snapshot_plain(e1, &e_hv, &e_log, &e_off);
    } else {
        if (_entry_load_plain_stable_raw(e1, &raw1)) {
            _entry_unpack(raw1, &e_hv, &e_log, &e_off);
            e1_has = (e_log != EMPTY_LOG_ID);
        } else {
            e1_has = _entry_snapshot(e1, &e_hv, &e_log, &e_off, NULL);
        }
    }
    if (e1_has) {
        e1_log = e_log;
        e1_off = e_off;
    }
    if (e1_has && e_hv == hv) {
        bool replaced = (e_log != (uint32_t)log_id || e_off != (uint32_t)offset);
        _entry_store(e1, hv, (uint32_t)log_id, (uint32_t)offset);
        if (replaced) {
            _retire_entry_item(e_log, e_off, 0, true, true);
        }
        return true;
    }

    __uint128_t raw2 = 0;
    bool e2_has;
    if (relaxed_plain_snapshot) {
        e2_has = _entry_snapshot_plain(e2, &e_hv, &e_log, &e_off);
    } else {
        if (_entry_load_plain_stable_raw(e2, &raw2)) {
            _entry_unpack(raw2, &e_hv, &e_log, &e_off);
            e2_has = (e_log != EMPTY_LOG_ID);
        } else {
            e2_has = _entry_snapshot(e2, &e_hv, &e_log, &e_off, NULL);
        }
    }
    if (e2_has) {
        e2_log = e_log;
        e2_off = e_off;
    }
    if (e2_has && e_hv == hv) {
        bool replaced = (e_log != (uint32_t)log_id || e_off != (uint32_t)offset);
        _entry_store(e2, hv, (uint32_t)log_id, (uint32_t)offset);
        if (replaced) {
            _retire_entry_item(e_log, e_off, 0, true, true);
        }
        return true;
    }

    if (!e1_has) {
        _entry_store(e1, hv, (uint32_t)log_id, (uint32_t)offset);
        _ht_items_inc(hashtable);
        return true;
    }
    if (!e2_has) {
        _entry_store(e2, hv, (uint32_t)log_id, (uint32_t)offset);
        _ht_items_inc(hashtable);
        return true;
    }

    /*
     * Keep fast path conservative: only recycle stale victims in-place.
     * Replacing live entries here drops index coverage under sustained writes
     * and inflates long-run miss ratio. For true collisions, fall back to the
     * normal cuckoo/resize path.
     */
    bool fast_reclaim_only =
        ht_lock_free_mode &&
        (__atomic_load_n(&heap.mlog_in_GC, __ATOMIC_RELAXED) == UINT32_MAX);
    bool e1_reclaim = !_entry_addr_valid_quick(e1_log, e1_off);
    if (!e1_reclaim && !fast_reclaim_only) {
        e1_reclaim = _entry_reclaimable(e1_log, e1_off, 0);
    }
    if (e1_reclaim) {
        _entry_store(e1, hv, (uint32_t)log_id, (uint32_t)offset);
        if (e1_log != EMPTY_LOG_ID) {
            _retire_entry_item(e1_log, e1_off, 0, false, true);
        }
        return true;
    }

    bool e2_reclaim = !_entry_addr_valid_quick(e2_log, e2_off);
    if (!e2_reclaim && !fast_reclaim_only) {
        e2_reclaim = _entry_reclaimable(e2_log, e2_off, 0);
    }
    if (e2_reclaim) {
        _entry_store(e2, hv, (uint32_t)log_id, (uint32_t)offset);
        if (e2_log != EMPTY_LOG_ID) {
            _retire_entry_item(e2_log, e2_off, 0, false, true);
        }
        return true;
    }

    return false;
}

bool
hashtable_put(struct item *it, uint64_t log_id, uint64_t offset)
{
    if (it == NULL) {
        return false;
    }
    uint64_t hv = _hash_key(item_key(it), it->klen);
    return _hashtable_put_with_hv(it, log_id, offset, hv);
}

bool
hashtable_put_prehashed(struct item *it, uint64_t log_id, uint64_t offset,
        uint64_t hv)
{
    return _hashtable_put_with_hv(it, log_id, offset, hv);
}

bool
hashtable_delete(const struct bstring *key)
{
    ASSERT(hashtable != NULL);
    if (key == NULL || key->data == NULL) {
        return false;
    }

    _ht_rdlock();
    uint64_t hv = _hash_key(key->data, key->len);
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    _lock_two(hashtable, b1, b2);

    struct hashtable_entry *e1 = &hashtable->table[b1];
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    if (_entry_snapshot(e1, &e_hv, &e_log, &e_off, NULL) &&
        e_hv == hv &&
        _entry_key_match_addr(e_log, e_off, key->data, key->len)) {
        _entry_clear(e1);
        _ht_items_dec(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        _spill_delete_by_key_hv(key->data, key->len, hv);
        return true;
    }

    struct hashtable_entry *e2 = &hashtable->table[b2];
    if (_entry_snapshot(e2, &e_hv, &e_log, &e_off, NULL) &&
        e_hv == hv &&
        _entry_key_match_addr(e_log, e_off, key->data, key->len)) {
        _entry_clear(e2);
        _ht_items_dec(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        _spill_delete_by_key_hv(key->data, key->len, hv);
        return true;
    }

    _unlock_two(hashtable, b1, b2);
    _ht_unlock();
    _spill_delete_by_key_hv(key->data, key->len, hv);
    return false;
}

bool
hashtable_evict(const char *oit_key, uint32_t oit_klen, uint64_t log_id,
        uint64_t offset)
{
    if (oit_key == NULL || oit_klen == 0) {
        return false;
    }
    uint64_t hv = _hash_key(oit_key, oit_klen);
    return hashtable_evict_prehashed(oit_key, oit_klen, log_id, offset, hv);
}

bool
hashtable_evict_prehashed(const char *oit_key, uint32_t oit_klen, uint64_t log_id,
        uint64_t offset, uint64_t hv)
{
    ASSERT(hashtable != NULL);
    if (oit_key == NULL || oit_klen == 0) {
        return false;
    }

    _ht_rdlock();
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    _lock_two(hashtable, b1, b2);

    struct hashtable_entry *e1 = &hashtable->table[b1];
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    if (_entry_snapshot(e1, &e_hv, &e_log, &e_off, NULL) &&
        e_hv == hv &&
        e_log == (uint32_t)log_id && e_off == (uint32_t)offset) {
        _entry_clear(e1);
        _ht_items_dec(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        _spill_delete_by_addr_hv(hv, (uint32_t)log_id, (uint32_t)offset);
        return true;
    }

    struct hashtable_entry *e2 = &hashtable->table[b2];
    if (_entry_snapshot(e2, &e_hv, &e_log, &e_off, NULL) &&
        e_hv == hv &&
        e_log == (uint32_t)log_id && e_off == (uint32_t)offset) {
        _entry_clear(e2);
        _ht_items_dec(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        _spill_delete_by_addr_hv(hv, (uint32_t)log_id, (uint32_t)offset);
        return true;
    }

    _unlock_two(hashtable, b1, b2);
    _ht_unlock();
    _spill_delete_by_addr_hv(hv, (uint32_t)log_id, (uint32_t)offset);
    return false;
}

static struct item *
__attribute__((noinline, cold))
_hashtable_get_spill_fallback(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas, bool pin_ref)
{
    uint32_t spill_log = EMPTY_LOG_ID;
    uint32_t spill_off = 0;
    struct item *ret = _spill_get_with_hv(key, klen, hv, &spill_log, cas,
                                          &spill_off, pin_ref);
    if (ret == NULL) {
        return NULL;
    }
    if (log_id != NULL) {
        *log_id = spill_log;
    }
    _ht_pressure_hot_mark_maybe(hv);
#if HT_SPILL_PROMOTE_ON_GET
    if (ht_lock_free_mode &&
        spill_log < heap.n_log &&
        _ht_admit_allow(hv) &&
        ((++ht_spill_promote_ctr & HT_SPILL_PROMOTE_GET_SAMPLE_MASK) == 0u) &&
        hashtable != NULL &&
        hashtable->n_buckets > 0 &&
        ((uint64_t)_ht_items_load(hashtable) * 100ULL <
         (uint64_t)hashtable->n_buckets * HT_SPILL_PROMOTE_MAX_LOAD_PCT) &&
        _entry_addr_valid(spill_log, spill_off)) {
        (void)_force_replace_put_no_retire(ret, hv, spill_log, spill_off);
    }
#endif
    return ret;
}

static struct item *
_hashtable_get_with_hv(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas, bool pin_ref,
        bool prefer_plain_snapshot);

static inline struct item *
_hashtable_get_guarded_fast_with_hv(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas)
{
    (void)key;
    (void)klen;

    if (hashtable == NULL || hashtable->n_buckets == 0) {
        return NULL;
    }
    if (__atomic_load_n(&heap.mlog_in_GC, __ATOMIC_RELAXED) != UINT32_MAX) {
        return _hashtable_get_with_hv(key, klen, hv, log_id, cas, false, true);
    }
#if TRACE_BOX_LATENCY
    uint64_t started_ns = trace_box_now_ns();
#endif
    _ht_rdlock();
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

#if HT_GET_PREFETCH
    __builtin_prefetch(&hashtable->table[b1], 0, 1);
    __builtin_prefetch(&hashtable->table[b2], 0, 1);
#endif

    struct hashtable_entry *e = &hashtable->table[b1];
    uint64_t e_hv = 0;
    uint32_t e_log = EMPTY_LOG_ID;
    uint32_t e_off = 0;
    for (uint32_t i = 0; i < 2; i++) {
        if (_entry_snapshot_plain(e, &e_hv, &e_log, &e_off) && e_hv == hv &&
            e_log < heap.n_log) {
            struct mlog *log = &heap.mlogs[e_log];
            size_t off = (size_t)e_off;
            uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
            uint32_t woff =
                __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
            if (base != NULL && off + ITEM_HDR_SIZE <= (size_t)woff) {
                struct item *ret = (struct item *)(base + off);
                if (log_id != NULL) {
                    *log_id = e_log;
                }
                if (cas != NULL) {
                    *cas = 0;
                }
                _ht_pressure_hot_mark_maybe(hv);
                _ht_unlock();
#if TRACE_BOX_LATENCY
                trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
                return ret;
            }
        }
        e = &hashtable->table[b2];
    }

    _ht_unlock();
    if (!_spill_ready()) {
#if TRACE_BOX_LATENCY
        trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
        return NULL;
    }
    struct item *ret =
        _hashtable_get_spill_fallback(key, klen, hv, log_id, cas, false);
#if TRACE_BOX_LATENCY
    trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
    return ret;
}

static struct item *
_hashtable_get_with_hv(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas, bool pin_ref,
        bool prefer_plain_snapshot)
{
#if TRACE_BOX_LATENCY
    uint64_t started_ns = trace_box_now_ns();
#endif
    ASSERT(hashtable != NULL);
    if (key == NULL || klen == 0) {
#if TRACE_BOX_LATENCY
        trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
        return NULL;
    }

    _ht_rdlock();
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

#if HT_GET_PREFETCH
    __builtin_prefetch(&hashtable->table[b1], 0, 1);
    __builtin_prefetch(&hashtable->table[b2], 0, 1);
#endif

    struct hashtable_entry *e1 = &hashtable->table[b1];
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    __uint128_t raw = 0;
    bool need_raw = !ht_lock_free_mode;
    bool plain_snapshot =
        prefer_plain_snapshot &&
        ht_lock_free_mode &&
        ht_single_front_fast_put &&
        (ht_no_gc_fast_mode || !pin_ref);
    bool plain_relaxed_snapshot =
        plain_snapshot &&
        !pin_ref &&
        (__atomic_load_n(&heap.mlog_in_GC, __ATOMIC_RELAXED) == UINT32_MAX);
    bool guarded_fast_match =
        plain_snapshot && !pin_ref && ht_lock_free_trust_hash;
    bool e1_has = plain_snapshot ?
        (plain_relaxed_snapshot ?
            _entry_snapshot_plain(e1, &e_hv, &e_log, &e_off) :
            _entry_snapshot_plain_stable(e1, &e_hv, &e_log, &e_off)) :
        _entry_snapshot(e1, &e_hv, &e_log, &e_off, need_raw ? &raw : NULL);
    if (e1_has && e_hv == hv) {
        struct item *ret;
        if (guarded_fast_match) {
            if (e_log >= heap.n_log) {
                ret = NULL;
            } else {
                struct mlog *log = &heap.mlogs[e_log];
                size_t off = (size_t)e_off;
                if (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0 &&
                    __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) == 0) {
                    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
                    uint32_t woff =
                        __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
                    if (base != NULL && off + ITEM_HDR_SIZE <= (size_t)woff) {
                        ret = (struct item *)(base + off);
                    } else {
                        ret = NULL;
                    }
                } else {
                    ret = _entry_item_match(e_log, e_off, key, klen, pin_ref);
                }
            }
        } else {
            ret = _entry_item_match(e_log, e_off, key, klen, pin_ref);
        }
        if (ret != NULL) {
            bool live = !item_is_deleted(ret);
            if (live &&
                (!need_raw || _entry_snapshot_match(e1, raw))) {
                if (log_id != NULL) {
                    *log_id = e_log;
                }
                if (cas != NULL) {
                    *cas = 0;
                }
                _ht_pressure_hot_mark_maybe(hv);
                _ht_unlock();
#if TRACE_BOX_LATENCY
                trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
                return ret;
            }
            if (pin_ref) {
                _entry_unpin_log(e_log);
            }
            (void)live;
        }
    }

    struct hashtable_entry *e2 = &hashtable->table[b2];
    bool e2_has = plain_snapshot ?
        (plain_relaxed_snapshot ?
            _entry_snapshot_plain(e2, &e_hv, &e_log, &e_off) :
            _entry_snapshot_plain_stable(e2, &e_hv, &e_log, &e_off)) :
        _entry_snapshot(e2, &e_hv, &e_log, &e_off, need_raw ? &raw : NULL);
    if (e2_has && e_hv == hv) {
        struct item *ret;
        if (guarded_fast_match) {
            if (e_log >= heap.n_log) {
                ret = NULL;
            } else {
                struct mlog *log = &heap.mlogs[e_log];
                size_t off = (size_t)e_off;
                if (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0 &&
                    __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) == 0) {
                    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
                    uint32_t woff =
                        __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
                    if (base != NULL && off + ITEM_HDR_SIZE <= (size_t)woff) {
                        ret = (struct item *)(base + off);
                    } else {
                        ret = NULL;
                    }
                } else {
                    ret = _entry_item_match(e_log, e_off, key, klen, pin_ref);
                }
            }
        } else {
            ret = _entry_item_match(e_log, e_off, key, klen, pin_ref);
        }
        if (ret != NULL) {
            bool live = !item_is_deleted(ret);
            if (live &&
                (!need_raw || _entry_snapshot_match(e2, raw))) {
                if (log_id != NULL) {
                    *log_id = e_log;
                }
                if (cas != NULL) {
                    *cas = 0;
                }
                _ht_pressure_hot_mark_maybe(hv);
                _ht_unlock();
#if TRACE_BOX_LATENCY
                trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
                return ret;
            }
            if (pin_ref) {
                _entry_unpin_log(e_log);
            }
            (void)live;
        }
    }

    _ht_unlock();
    if (!_spill_ready()) {
#if TRACE_BOX_LATENCY
        trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
        return NULL;
    }
    struct item *ret =
        _hashtable_get_spill_fallback(key, klen, hv, log_id, cas, pin_ref);
#if TRACE_BOX_LATENCY
    trace_box_record_hash_latency(TRACE_BOX_KIND_HASH_GET, started_ns);
#endif
    return ret;
}

struct item *
hashtable_get(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas)
{
    if (key == NULL || klen == 0) {
        return NULL;
    }
    return hashtable_get_prehashed(key, klen, _hash_key(key, klen), log_id, cas);
}

struct item *
hashtable_get_prehashed(const char *key, uint32_t klen, uint64_t hv,
                        uint32_t *log_id, uint64_t *cas)
{
    if (key == NULL || klen == 0) {
        return NULL;
    }
    return _hashtable_get_with_hv(key, klen, hv, log_id, cas, false, false);
}

struct item *
hashtable_get_guarded(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas)
{
    if (key == NULL || klen == 0) {
        return NULL;
    }
    return hashtable_get_guarded_prehashed(key, klen, _hash_key(key, klen),
                                           log_id, cas);
}

struct item *
hashtable_get_guarded_prehashed(const char *key, uint32_t klen, uint64_t hv,
                                uint32_t *log_id, uint64_t *cas)
{
    if (key == NULL || klen == 0) {
        return NULL;
    }
    if (ht_lock_free_mode &&
        ht_single_front_fast_put &&
        ht_lock_free_trust_hash) {
        return _hashtable_get_guarded_fast_with_hv(key, klen, hv, log_id, cas);
    }
    return _hashtable_get_with_hv(key, klen, hv, log_id, cas, false, true);
}

struct item *
hashtable_get_guarded_prehashed_fast(const char *key, uint32_t klen, uint64_t hv,
                                     uint32_t *log_id, uint64_t *cas)
{
    return _hashtable_get_guarded_fast_with_hv(key, klen, hv, log_id, cas);
}

struct item *
hashtable_get_ref(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas)
{
    if (key == NULL || klen == 0) {
        return NULL;
    }
    return hashtable_get_ref_prehashed(key, klen, _hash_key(key, klen),
                                       log_id, cas);
}

struct item *
hashtable_get_ref_prehashed(const char *key, uint32_t klen, uint64_t hv,
                            uint32_t *log_id, uint64_t *cas)
{
    if (key == NULL || klen == 0) {
        return NULL;
    }
    return _hashtable_get_with_hv(key, klen, hv, log_id, cas, true, false);
}

bool
hashtable_relink_it(const char *oit_key, uint32_t oit_klen,
        uint64_t old_log_id, uint64_t old_offset,
        uint64_t new_log_id, uint64_t new_offset)
{
    ASSERT(hashtable != NULL);
    if (oit_key == NULL || oit_klen == 0) {
        return false;
    }

    _ht_rdlock();
    uint64_t hv = _hash_key(oit_key, oit_klen);
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    _lock_two(hashtable, b1, b2);

    struct hashtable_entry *e1 = &hashtable->table[b1];
    uint64_t e_hv;
    uint32_t e_log;
    uint32_t e_off;
    if (_entry_snapshot(e1, &e_hv, &e_log, &e_off, NULL) &&
        e_hv == hv &&
        e_log == (uint32_t)old_log_id && e_off == (uint32_t)old_offset) {
        _entry_store(e1, hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }

    struct hashtable_entry *e2 = &hashtable->table[b2];
    if (_entry_snapshot(e2, &e_hv, &e_log, &e_off, NULL) &&
        e_hv == hv &&
        e_log == (uint32_t)old_log_id && e_off == (uint32_t)old_offset) {
        _entry_store(e2, hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }

    _unlock_two(hashtable, b1, b2);
    _ht_unlock();
    return false;
}

bool
hashtable_relink_or_insert_it(const char *oit_key, uint32_t oit_klen,
        uint64_t old_log_id, uint64_t old_offset,
        uint64_t new_log_id, uint64_t new_offset)
{
    ASSERT(hashtable != NULL);
    if (oit_key == NULL || oit_klen == 0) {
        return false;
    }

    _ht_rdlock();
    uint64_t hv = _hash_key(oit_key, oit_klen);
    size_t mask = hashtable->n_buckets - 1;
    size_t b1 = _bucket_1(hv, mask);
    size_t b2 = _bucket_2(hv, mask);
    if (b1 == b2) {
        b2 = (b1 + 1) & mask;
    }

    _lock_two(hashtable, b1, b2);

    struct hashtable_entry *e1 = &hashtable->table[b1];
    struct hashtable_entry *e2 = &hashtable->table[b2];
    uint64_t e1_hv = 0;
    uint32_t e1_log = EMPTY_LOG_ID;
    uint32_t e1_off = 0;
    uint64_t e2_hv = 0;
    uint32_t e2_log = EMPTY_LOG_ID;
    uint32_t e2_off = 0;

    bool e1_has = _entry_snapshot(e1, &e1_hv, &e1_log, &e1_off, NULL);
    if (e1_has && e1_hv == hv &&
        e1_log == (uint32_t)old_log_id && e1_off == (uint32_t)old_offset) {
        _entry_store(e1, hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }

    bool e2_has = _entry_snapshot(e2, &e2_hv, &e2_log, &e2_off, NULL);
    if (e2_has && e2_hv == hv &&
        e2_log == (uint32_t)old_log_id && e2_off == (uint32_t)old_offset) {
        _entry_store(e2, hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }

    bool fast_stale_probe =
        ht_lock_free_mode &&
        ht_single_front_fast_put &&
        ht_lock_free_trust_hash;
    proc_time_i now = 0;
    bool have_now = false;
#define ENSURE_NOW()                                                          \
    do {                                                                      \
        if (!have_now) {                                                      \
            now = time_proc_sec();                                            \
            have_now = true;                                                  \
        }                                                                     \
    } while (0)

    if (e1_has) {
        bool stale = false;
        if (fast_stale_probe) {
            stale = !_entry_addr_valid_quick(e1_log, e1_off);
            if (!stale &&
                (e1_hv == hv || __atomic_load_n(&ht_pressure_hot_enabled, __ATOMIC_RELAXED) != 0)) {
                ENSURE_NOW();
                stale = _entry_reclaimable(e1_log, e1_off, now);
            }
        } else {
            ENSURE_NOW();
            stale = (!_entry_addr_valid(e1_log, e1_off) ||
                     _entry_reclaimable(e1_log, e1_off, now));
        }
        if (stale) {
            _entry_clear(e1);
            _ht_items_dec(hashtable);
            e1_has = false;
        }
    }
    if (e2_has) {
        bool t_has = _entry_snapshot(e2, &e2_hv, &e2_log, &e2_off, NULL);
        if (!t_has) {
            e2_has = false;
        } else {
            bool stale = false;
            if (fast_stale_probe) {
                stale = !_entry_addr_valid_quick(e2_log, e2_off);
                if (!stale &&
                    (e2_hv == hv || __atomic_load_n(&ht_pressure_hot_enabled, __ATOMIC_RELAXED) != 0)) {
                    ENSURE_NOW();
                    stale = _entry_reclaimable(e2_log, e2_off, now);
                }
            } else {
                ENSURE_NOW();
                stale = (!_entry_addr_valid(e2_log, e2_off) ||
                         _entry_reclaimable(e2_log, e2_off, now));
            }
            if (stale) {
                _entry_clear(e2);
                _ht_items_dec(hashtable);
                e2_has = false;
            }
        }
    }

#undef ENSURE_NOW

    if (e1_has) {
        if (_entry_snapshot(e1, &e1_hv, &e1_log, &e1_off, NULL) &&
            e1_hv == hv &&
            (ht_lock_free_mode ||
             _entry_key_match_addr(e1_log, e1_off, oit_key, oit_klen))) {
            _unlock_two(hashtable, b1, b2);
            _ht_unlock();
            return false;
        }
    }
    if (e2_has) {
        if (_entry_snapshot(e2, &e2_hv, &e2_log, &e2_off, NULL) &&
            e2_hv == hv &&
            (ht_lock_free_mode ||
             _entry_key_match_addr(e2_log, e2_off, oit_key, oit_klen))) {
            _unlock_two(hashtable, b1, b2);
            _ht_unlock();
            return false;
        }
    }

    if (!e1_has) {
        _entry_store(e1, hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }
    if (!e2_has) {
        _entry_store(e2, hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        _ht_items_inc(hashtable);
        _unlock_two(hashtable, b1, b2);
        _ht_unlock();
        return true;
    }

    _unlock_two(hashtable, b1, b2);
    _ht_unlock();

    /*
     * GC move path can hit transient/full buckets even when the moved item is
     * still valid. Fall back to the normal insert path (with cuckoo/resize)
     * instead of dropping the moved item index entry.
     */
    if (new_log_id < heap.n_log &&
        _entry_addr_valid((uint32_t)new_log_id, (uint32_t)new_offset)) {
        struct item *nit =
            _entry_item_by_addr((uint32_t)new_log_id, (uint32_t)new_offset);
        if (nit != NULL &&
            nit->klen == oit_klen &&
            cc_memcmp(item_key(nit), oit_key, oit_klen) == 0) {
            bool prev_bypass = ht_admit_bypass;
            ht_admit_bypass = true;
            for (uint32_t retry = 0; retry < 4u; retry++) {
                if (_hashtable_put_with_hv(
                        nit, (uint64_t)new_log_id, (uint64_t)new_offset, hv)) {
                    ht_admit_bypass = prev_bypass;
                    return true;
                }
                if (retry + 1u < 4u) {
                    sched_yield();
                }
            }
            ht_admit_bypass = prev_bypass;
            /*
             * GC relink fallback: spill to secondary index instead of forcing
             * replacement in the primary table hot set.
             */
            return _spill_put(hv, (uint32_t)new_log_id, (uint32_t)new_offset);
        }
    }
    return false;
}

static inline bool
_entry_live_item_ttl_info(uint32_t log_id, uint32_t offset, proc_time_i now,
                          uint32_t *exp_time, size_t *it_sz, bool *expired)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (log->accessible == 0) {
        return false;
    }
    if (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0 ||
        __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0) {
        return false;
    }

    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    if ((size_t)offset + ITEM_HDR_SIZE > (size_t)woff) {
        return false;
    }

    size_t cap = _log_capacity_fast(log_id);
    if (cap > (size_t)woff) {
        cap = (size_t)woff;
    }
    size_t sz = 0;
    if (!_item_addr_valid(base, cap, offset, &sz)) {
        return false;
    }
    struct item *it = (struct item *)(base + offset);
    if (item_is_deleted(it)) {
        return false;
    }
    bool has_ttl = (it->expiration_time != 0);
    if (!has_ttl && heap.heap_size < (size_t)(2ULL << 30)) {
        return false;
    }
    bool is_expired = has_ttl ? item_is_expired(it, now) : false;
    if (exp_time != NULL) {
        /*
         * No-TTL entries are eligible only in force-ranked reclaim passes.
         * Using INT32_MAX keeps them out of near-expiry windows.
         */
        *exp_time = has_ttl ? it->expiration_time : (uint32_t)INT32_MAX;
    }
    if (it_sz != NULL) {
        *it_sz = sz;
    }
    if (expired != NULL) {
        *expired = is_expired;
    }

    return true;
}

static size_t
_reclaim_expired_from_primary(size_t need_bytes, proc_time_i now,
                              bool *saw_expired)
{
    if (hashtable == NULL || hashtable->table == NULL || need_bytes == 0) {
        return 0;
    }

    size_t scan_budget =
        _pressure_scan_budget(hashtable->n_buckets, need_bytes);
    if (scan_budget == 0) {
        return 0;
    }
    size_t scan_start = _pressure_scan_start(&ht_pressure_scan_cursor_primary,
                                             hashtable->n_buckets, scan_budget);

    size_t reclaimed = 0;
    _ht_rdlock();
    for (size_t step = 0; step < scan_budget; step++) {
        if (reclaimed >= need_bytes) {
            break;
        }
        size_t i = scan_start + step;
        if (i >= hashtable->n_buckets) {
            i -= hashtable->n_buckets;
        }
        _lock_bucket(hashtable, i);
        struct hashtable_entry *e = &hashtable->table[i];
        uint64_t hv = 0;
        uint32_t log_id = EMPTY_LOG_ID;
        uint32_t offset = 0;
        __uint128_t raw = 0;
        bool has = _entry_snapshot(e, &hv, &log_id, &offset, &raw);
        (void)hv;
        if (has) {
            uint32_t exp = 0;
            size_t it_sz = 0;
            bool expired = false;
            if (_entry_live_item_ttl_info(log_id, offset, now, &exp, &it_sz, &expired) &&
                expired) {
                if (saw_expired != NULL) {
                    *saw_expired = true;
                }
                bool cleared = false;
                if (ht_lock_free_mode) {
                    cleared = _entry_try_clear_if_match(e, raw);
                } else {
                    _entry_clear(e);
                    cleared = true;
                }
                if (cleared) {
                    _ht_items_dec(hashtable);
                    _retire_entry_item(log_id, offset, now, true, true);
                    reclaimed += it_sz;
                }
            }
        }
        _unlock_bucket(hashtable, i);
    }
    _ht_unlock();

    return reclaimed;
}

static size_t
_reclaim_expired_from_spill(size_t need_bytes, proc_time_i now, bool *saw_expired)
{
    if (!_spill_ready() || _spill_items_load() == 0 || need_bytes == 0) {
        return 0;
    }

    size_t scan_budget = _pressure_scan_budget(spill_n_buckets, need_bytes);
    if (scan_budget == 0) {
        return 0;
    }
    size_t scan_start =
        _pressure_scan_start(&ht_pressure_scan_cursor_spill, spill_n_buckets,
                             scan_budget);

    size_t reclaimed = 0;
    for (size_t step = 0; step < scan_budget; step++) {
        if (reclaimed >= need_bytes) {
            break;
        }
        size_t i = scan_start + step;
        if (i >= spill_n_buckets) {
            i -= spill_n_buckets;
        }
        struct hashtable_entry *e = &spill_table[i];
        uint64_t hv = 0;
        uint32_t log_id = EMPTY_LOG_ID;
        uint32_t offset = 0;
        __uint128_t raw = 0;
        if (!_entry_snapshot(e, &hv, &log_id, &offset, &raw)) {
            continue;
        }
        (void)hv;
        uint32_t exp = 0;
        size_t it_sz = 0;
        bool expired = false;
        if (_entry_live_item_ttl_info(log_id, offset, now, &exp, &it_sz, &expired) &&
            expired) {
            if (saw_expired != NULL) {
                *saw_expired = true;
            }
            if (_entry_try_clear_if_match(e, raw)) {
                _spill_items_dec();
                _retire_entry_item(log_id, offset, now, true, true);
                reclaimed += it_sz;
            }
        }
    }

    return reclaimed;
}

static inline bool
_pressure_reclaim_candidate_better(const struct pressure_reclaim_candidate *a,
                                   const struct pressure_reclaim_candidate *b)
{
    if (a->exp_time != b->exp_time) {
        return a->exp_time < b->exp_time;
    }
    if (a->cold != b->cold) {
        return a->cold && !b->cold;
    }
    if (a->it_sz != b->it_sz) {
        return a->it_sz > b->it_sz;
    }
    return a->idx < b->idx;
}

static inline void
_pressure_victim_cache_insert_locked(struct pressure_reclaim_candidate *cache,
                                     const struct pressure_reclaim_candidate *cand)
{
    size_t cap = _ht_pressure_victim_cache_cap();
    if (cap == 0 || cap > (size_t)HT_PRESSURE_VICTIM_CACHE_CAP) {
        cap = (size_t)HT_PRESSURE_VICTIM_CACHE_CAP;
    }
    size_t empty = cap;
    size_t worst = cap;

    for (size_t i = 0; i < cap; i++) {
        if (!cache[i].valid) {
            empty = i;
            break;
        }
        if (cache[i].idx == cand->idx && cache[i].raw == cand->raw) {
            cache[i] = *cand;
            cache[i].valid = true;
            return;
        }
        if (worst == cap ||
            _pressure_reclaim_candidate_better(&cache[worst], &cache[i])) {
            worst = i;
        }
    }

    if (empty < cap) {
        cache[empty] = *cand;
        cache[empty].valid = true;
        return;
    }
    if (worst < cap &&
        _pressure_reclaim_candidate_better(cand, &cache[worst])) {
        cache[worst] = *cand;
        cache[worst].valid = true;
    }
}

static inline void
_pressure_victim_cache_batch_note(struct pressure_reclaim_candidate *cache,
                                  const struct pressure_reclaim_candidate *cands,
                                  size_t n_cands)
{
    if (!_ht_pressure_victim_cache_enabled() ||
        cache == NULL || cands == NULL || n_cands == 0) {
        return;
    }
    size_t cap = _ht_pressure_victim_cache_cap();
    if (cap == 0 || cap > (size_t)HT_PRESSURE_VICTIM_CACHE_CAP) {
        cap = (size_t)HT_PRESSURE_VICTIM_CACHE_CAP;
    }
    size_t limit = n_cands;
    if (limit > cap) {
        limit = cap;
    }
    if (limit > (size_t)HT_PRESSURE_VICTIM_CACHE_BATCH_MAX) {
        limit = (size_t)HT_PRESSURE_VICTIM_CACHE_BATCH_MAX;
    }

    pthread_mutex_lock(&ht_pressure_victim_cache_lock);
    for (size_t i = 0; i < limit; i++) {
        struct pressure_reclaim_candidate cand = cands[i];
        cand.valid = true;
        _pressure_victim_cache_insert_locked(cache, &cand);
    }
    pthread_mutex_unlock(&ht_pressure_victim_cache_lock);
}

static inline void
_pressure_victim_cache_invalidate(struct pressure_reclaim_candidate *cache,
                                  size_t idx, __uint128_t raw)
{
    if (!_ht_pressure_victim_cache_enabled() || cache == NULL) {
        return;
    }
    size_t cap = _ht_pressure_victim_cache_cap();
    if (cap == 0 || cap > (size_t)HT_PRESSURE_VICTIM_CACHE_CAP) {
        cap = (size_t)HT_PRESSURE_VICTIM_CACHE_CAP;
    }
    pthread_mutex_lock(&ht_pressure_victim_cache_lock);
    for (size_t i = 0; i < cap; i++) {
        if (cache[i].valid && cache[i].idx == idx && cache[i].raw == raw) {
            cache[i].valid = false;
            break;
        }
    }
    pthread_mutex_unlock(&ht_pressure_victim_cache_lock);
}

static inline void
_pressure_reclaim_candidate_push(struct pressure_reclaim_candidate *cands,
                                 size_t *n_cands,
                                 const struct pressure_reclaim_candidate *cand)
{
    if (*n_cands < (size_t)HT_PRESSURE_RECLAIM_MAX_CANDIDATES) {
        cands[*n_cands] = *cand;
        (*n_cands)++;
        return;
    }

    size_t worst = 0;
    for (size_t i = 1; i < *n_cands; i++) {
        if (_pressure_reclaim_candidate_better(&cands[worst], &cands[i])) {
            worst = i;
        }
    }
    if (_pressure_reclaim_candidate_better(cand, &cands[worst])) {
        cands[worst] = *cand;
    }
}

static int
_pressure_reclaim_candidate_cmp(const void *a, const void *b)
{
    const struct pressure_reclaim_candidate *ca =
        (const struct pressure_reclaim_candidate *)a;
    const struct pressure_reclaim_candidate *cb =
        (const struct pressure_reclaim_candidate *)b;
    if (_pressure_reclaim_candidate_better(ca, cb)) {
        return -1;
    }
    if (_pressure_reclaim_candidate_better(cb, ca)) {
        return 1;
    }
    return 0;
}

static size_t
_pressure_victim_cache_try_reclaim_primary(size_t need_bytes, proc_time_i now,
                                           proc_time_i cutoff, bool cold_only)
{
    if (!_ht_pressure_victim_cache_enabled() ||
        hashtable == NULL || hashtable->table == NULL || need_bytes == 0 ||
        ht_pressure_victim_cache_primary == NULL) {
        return 0;
    }

    struct pressure_reclaim_candidate cands[HT_PRESSURE_VICTIM_CACHE_CAP];
    size_t n_cands = 0;
    size_t cap = _ht_pressure_victim_cache_cap();
    if (cap == 0 || cap > (size_t)HT_PRESSURE_VICTIM_CACHE_CAP) {
        cap = (size_t)HT_PRESSURE_VICTIM_CACHE_CAP;
    }

    pthread_mutex_lock(&ht_pressure_victim_cache_lock);
    for (size_t i = 0; i < cap; i++) {
        const struct pressure_reclaim_candidate *cand =
            &ht_pressure_victim_cache_primary[i];
        if (!cand->valid) {
            continue;
        }
        if ((proc_time_i)cand->exp_time > cutoff) {
            continue;
        }
        if (cold_only && !cand->cold) {
            continue;
        }
        cands[n_cands++] = *cand;
    }
    pthread_mutex_unlock(&ht_pressure_victim_cache_lock);

    if (n_cands == 0) {
        return 0;
    }

    qsort(cands, n_cands, sizeof(cands[0]), _pressure_reclaim_candidate_cmp);
    _pressure_victim_cache_batch_note(ht_pressure_victim_cache_primary, cands,
                                      n_cands);

    size_t reclaimed = 0;
    for (size_t i = 0; i < n_cands && reclaimed < need_bytes; i++) {
        struct pressure_reclaim_candidate *cand = &cands[i];
        _lock_bucket(hashtable, cand->idx);
        struct hashtable_entry *e = &hashtable->table[cand->idx];
        /*
         * Candidate list is built in a previous scan pass; by the time we
         * revisit this slot another thread may have already overwritten it.
         * Always match on raw entry to avoid deleting unrelated fresh data.
         */
        bool cleared = _entry_try_clear_if_match(e, cand->raw);
        _unlock_bucket(hashtable, cand->idx);

        _pressure_victim_cache_invalidate(ht_pressure_victim_cache_primary,
                                          cand->idx, cand->raw);
        if (cleared) {
            _ht_items_dec(hashtable);
            _retire_entry_item(cand->log_id, cand->offset, now, true, true);
            reclaimed += cand->it_sz;
        }
    }

    return reclaimed;
}

static size_t
_pressure_victim_cache_try_reclaim_spill(size_t need_bytes, proc_time_i now,
                                         proc_time_i cutoff, bool cold_only)
{
    if (!_ht_pressure_victim_cache_enabled() ||
        !_spill_ready() || _spill_items_load() == 0 || need_bytes == 0 ||
        ht_pressure_victim_cache_spill == NULL) {
        return 0;
    }

    struct pressure_reclaim_candidate cands[HT_PRESSURE_VICTIM_CACHE_CAP];
    size_t n_cands = 0;
    size_t cap = _ht_pressure_victim_cache_cap();
    if (cap == 0 || cap > (size_t)HT_PRESSURE_VICTIM_CACHE_CAP) {
        cap = (size_t)HT_PRESSURE_VICTIM_CACHE_CAP;
    }

    pthread_mutex_lock(&ht_pressure_victim_cache_lock);
    for (size_t i = 0; i < cap; i++) {
        const struct pressure_reclaim_candidate *cand =
            &ht_pressure_victim_cache_spill[i];
        if (!cand->valid) {
            continue;
        }
        if ((proc_time_i)cand->exp_time > cutoff) {
            continue;
        }
        if (cold_only && !cand->cold) {
            continue;
        }
        cands[n_cands++] = *cand;
    }
    pthread_mutex_unlock(&ht_pressure_victim_cache_lock);

    if (n_cands == 0) {
        return 0;
    }

    qsort(cands, n_cands, sizeof(cands[0]), _pressure_reclaim_candidate_cmp);
    _pressure_victim_cache_batch_note(ht_pressure_victim_cache_spill, cands,
                                      n_cands);

    size_t reclaimed = 0;
    for (size_t i = 0; i < n_cands && reclaimed < need_bytes; i++) {
        struct pressure_reclaim_candidate *cand = &cands[i];
        struct hashtable_entry *e = &spill_table[cand->idx];
        bool cleared = _entry_try_clear_if_match(e, cand->raw);
        _pressure_victim_cache_invalidate(ht_pressure_victim_cache_spill,
                                          cand->idx, cand->raw);
        if (cleared) {
            _spill_items_dec();
            _retire_entry_item(cand->log_id, cand->offset, now, true, true);
            reclaimed += cand->it_sz;
        }
    }

    return reclaimed;
}

static size_t
_reclaim_ranked_from_primary(size_t need_bytes, proc_time_i now,
                             proc_time_i cutoff, bool cold_only)
{
    if (hashtable == NULL || hashtable->table == NULL || need_bytes == 0) {
        return 0;
    }

    size_t scan_budget =
        _pressure_scan_budget(hashtable->n_buckets, need_bytes);
    if (scan_budget == 0) {
        return 0;
    }
    size_t scan_start = _pressure_scan_start(&ht_pressure_scan_cursor_primary,
                                             hashtable->n_buckets, scan_budget);

    struct pressure_reclaim_candidate cands[HT_PRESSURE_RECLAIM_MAX_CANDIDATES];
    size_t n_cands = 0;
    _ht_rdlock();
    for (size_t step = 0; step < scan_budget; step++) {
        size_t i = scan_start + step;
        if (i >= hashtable->n_buckets) {
            i -= hashtable->n_buckets;
        }
        _lock_bucket(hashtable, i);
        struct hashtable_entry *e = &hashtable->table[i];
        uint64_t hv = 0;
        uint32_t log_id = EMPTY_LOG_ID;
        uint32_t offset = 0;
        __uint128_t raw = 0;
        bool has = _entry_snapshot(e, &hv, &log_id, &offset, &raw);
        if (has) {
            uint32_t exp = 0;
            size_t it_sz = 0;
            bool expired = false;
            if (_entry_live_item_ttl_info(log_id, offset, now, &exp, &it_sz, &expired) &&
                !expired &&
                (proc_time_i)exp <= cutoff) {
                bool cold = !_ht_pressure_hot_recent(hv);
                if (!cold_only || cold) {
                    struct pressure_reclaim_candidate cand = {
                        .idx = i,
                        .raw = raw,
                        .log_id = log_id,
                        .offset = offset,
                        .exp_time = exp,
                        .it_sz = it_sz,
                        .cold = cold,
                    };
                    _pressure_reclaim_candidate_push(cands, &n_cands, &cand);
                }
            }
        }
        _unlock_bucket(hashtable, i);
    }
    _ht_unlock();

    if (n_cands == 0) {
        return 0;
    }

    qsort(cands, n_cands, sizeof(cands[0]), _pressure_reclaim_candidate_cmp);

    size_t reclaimed = 0;
    for (size_t i = 0; i < n_cands && reclaimed < need_bytes; i++) {
        struct pressure_reclaim_candidate *cand = &cands[i];
        _lock_bucket(hashtable, cand->idx);
        struct hashtable_entry *e = &hashtable->table[cand->idx];
        bool cleared = _entry_try_clear_if_match(e, cand->raw);
        _unlock_bucket(hashtable, cand->idx);
        if (cleared) {
            _ht_items_dec(hashtable);
            _retire_entry_item(cand->log_id, cand->offset, now, true, true);
            reclaimed += cand->it_sz;
        }
    }

    return reclaimed;
}

static size_t
_reclaim_ranked_from_spill(size_t need_bytes, proc_time_i now,
                           proc_time_i cutoff, bool cold_only)
{
    if (!_spill_ready() || _spill_items_load() == 0 || need_bytes == 0) {
        return 0;
    }

    size_t scan_budget = _pressure_scan_budget(spill_n_buckets, need_bytes);
    if (scan_budget == 0) {
        return 0;
    }
    size_t scan_start =
        _pressure_scan_start(&ht_pressure_scan_cursor_spill, spill_n_buckets,
                             scan_budget);

    struct pressure_reclaim_candidate cands[HT_PRESSURE_RECLAIM_MAX_CANDIDATES];
    size_t n_cands = 0;

    for (size_t step = 0; step < scan_budget; step++) {
        size_t i = scan_start + step;
        if (i >= spill_n_buckets) {
            i -= spill_n_buckets;
        }
        struct hashtable_entry *e = &spill_table[i];
        uint64_t hv = 0;
        uint32_t log_id = EMPTY_LOG_ID;
        uint32_t offset = 0;
        __uint128_t raw = 0;
        if (!_entry_snapshot(e, &hv, &log_id, &offset, &raw)) {
            continue;
        }
        uint32_t exp = 0;
        size_t it_sz = 0;
        bool expired = false;
        if (_entry_live_item_ttl_info(log_id, offset, now, &exp, &it_sz, &expired) &&
            !expired &&
            (proc_time_i)exp <= cutoff) {
            bool cold = !_ht_pressure_hot_recent(hv);
            if (!cold_only || cold) {
                struct pressure_reclaim_candidate cand = {
                    .idx = i,
                    .raw = raw,
                    .log_id = log_id,
                    .offset = offset,
                    .exp_time = exp,
                    .it_sz = it_sz,
                    .cold = cold,
                };
                _pressure_reclaim_candidate_push(cands, &n_cands, &cand);
            }
        }
    }

    if (n_cands == 0) {
        return 0;
    }

    qsort(cands, n_cands, sizeof(cands[0]), _pressure_reclaim_candidate_cmp);

    size_t reclaimed = 0;
    for (size_t i = 0; i < n_cands && reclaimed < need_bytes; i++) {
        struct pressure_reclaim_candidate *cand = &cands[i];
        struct hashtable_entry *e = &spill_table[cand->idx];
        if (_entry_try_clear_if_match(e, cand->raw)) {
            _spill_items_dec();
            _retire_entry_item(cand->log_id, cand->offset, now, true, true);
            reclaimed += cand->it_sz;
        }
    }

    return reclaimed;
}

static size_t
_reclaim_near_expiry_from_primary(size_t need_bytes, proc_time_i now,
                                  proc_time_i cutoff, bool cold_only)
{
    if (hashtable == NULL || hashtable->table == NULL || need_bytes == 0) {
        return 0;
    }

    size_t scan_budget =
        _pressure_scan_budget(hashtable->n_buckets, need_bytes);
    if (scan_budget == 0) {
        return 0;
    }
    size_t scan_start = _pressure_scan_start(&ht_pressure_scan_cursor_primary,
                                             hashtable->n_buckets, scan_budget);

    size_t reclaimed = 0;
    _ht_rdlock();
    for (size_t step = 0; step < scan_budget; step++) {
        if (reclaimed >= need_bytes) {
            break;
        }
        size_t i = scan_start + step;
        if (i >= hashtable->n_buckets) {
            i -= hashtable->n_buckets;
        }
        _lock_bucket(hashtable, i);
        struct hashtable_entry *e = &hashtable->table[i];
        uint64_t hv = 0;
        uint32_t log_id = EMPTY_LOG_ID;
        uint32_t offset = 0;
        __uint128_t raw = 0;
        bool has = _entry_snapshot(e, &hv, &log_id, &offset, &raw);
        if (has) {
            uint32_t exp = 0;
            size_t it_sz = 0;
            bool expired = false;
            if (_entry_live_item_ttl_info(log_id, offset, now, &exp, &it_sz, &expired) &&
                !expired &&
                (proc_time_i)exp <= cutoff &&
                (!cold_only || !_ht_pressure_hot_recent(hv))) {
                bool cleared = false;
                if (ht_lock_free_mode) {
                    cleared = _entry_try_clear_if_match(e, raw);
                } else {
                    _entry_clear(e);
                    cleared = true;
                }
                if (cleared) {
                    _ht_items_dec(hashtable);
                    _retire_entry_item(log_id, offset, now, true, true);
                    reclaimed += it_sz;
                }
            }
        }
        _unlock_bucket(hashtable, i);
    }
    _ht_unlock();

    return reclaimed;
}

static size_t
_reclaim_near_expiry_from_spill(size_t need_bytes, proc_time_i now,
                                proc_time_i cutoff, bool cold_only)
{
    if (!_spill_ready() || _spill_items_load() == 0 || need_bytes == 0) {
        return 0;
    }

    size_t scan_budget = _pressure_scan_budget(spill_n_buckets, need_bytes);
    if (scan_budget == 0) {
        return 0;
    }
    size_t scan_start =
        _pressure_scan_start(&ht_pressure_scan_cursor_spill, spill_n_buckets,
                             scan_budget);

    size_t reclaimed = 0;
    for (size_t step = 0; step < scan_budget; step++) {
        if (reclaimed >= need_bytes) {
            break;
        }
        size_t i = scan_start + step;
        if (i >= spill_n_buckets) {
            i -= spill_n_buckets;
        }
        struct hashtable_entry *e = &spill_table[i];
        uint64_t hv = 0;
        uint32_t log_id = EMPTY_LOG_ID;
        uint32_t offset = 0;
        __uint128_t raw = 0;
        if (!_entry_snapshot(e, &hv, &log_id, &offset, &raw)) {
            continue;
        }
        uint32_t exp = 0;
        size_t it_sz = 0;
        bool expired = false;
        if (_entry_live_item_ttl_info(log_id, offset, now, &exp, &it_sz, &expired) &&
            !expired &&
            (proc_time_i)exp <= cutoff &&
            (!cold_only || !_ht_pressure_hot_recent(hv))) {
            if (_entry_try_clear_if_match(e, raw)) {
                _spill_items_dec();
                _retire_entry_item(log_id, offset, now, true, true);
                reclaimed += it_sz;
            }
        }
    }

    return reclaimed;
}

size_t
hashtable_reclaim_ttl_pressure(size_t need_bytes)
{
    if (need_bytes == 0 || hashtable == NULL) {
        return 0;
    }

    proc_time_i now = time_proc_sec();
    bool saw_expired = false;
    size_t reclaimed = 0;

    reclaimed += _reclaim_expired_from_primary(need_bytes - reclaimed, now,
                                               &saw_expired);
    if (reclaimed < need_bytes) {
        reclaimed += _reclaim_expired_from_spill(need_bytes - reclaimed, now,
                                                 &saw_expired);
    }
    if (reclaimed >= need_bytes) {
        return reclaimed;
    }
    /*
     * If expired entries exist but one scan window is insufficient, run one
     * extra expired pass before touching live entries.
     */
    if (saw_expired) {
        reclaimed += _reclaim_expired_from_primary(need_bytes - reclaimed, now,
                                                   NULL);
        if (reclaimed < need_bytes) {
            reclaimed += _reclaim_expired_from_spill(need_bytes - reclaimed, now,
                                                     NULL);
        }
        if (reclaimed >= need_bytes) {
            return reclaimed;
        }
    }

    proc_time_i hot_active_until = now;
    if (hot_active_until <=
        (proc_time_i)(INT32_MAX - (proc_time_i)HT_PRESSURE_HOT_ACTIVE_SEC)) {
        hot_active_until += (proc_time_i)HT_PRESSURE_HOT_ACTIVE_SEC;
    } else {
        hot_active_until = (proc_time_i)INT32_MAX;
    }
    __atomic_store_n(&ht_pressure_hot_active_until, hot_active_until,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&ht_pressure_hot_enabled, 1u, __ATOMIC_RELAXED);

    static const uint32_t near_expiry_windows_sec[] = {
        60u, 300u, 900u
    };
    size_t nwin =
        sizeof(near_expiry_windows_sec) / sizeof(near_expiry_windows_sec[0]);
    for (size_t i = 0; i < nwin && reclaimed < need_bytes; i++) {
        proc_time_i window = (proc_time_i)near_expiry_windows_sec[i];
        proc_time_i cutoff = now;
        if (window <= (proc_time_i)(INT32_MAX - now)) {
            cutoff = now + window;
        } else {
            cutoff = (proc_time_i)INT32_MAX;
        }
        reclaimed += _pressure_victim_cache_try_reclaim_primary(
            need_bytes - reclaimed, now, cutoff, true);
        if (reclaimed < need_bytes) {
            reclaimed += _pressure_victim_cache_try_reclaim_spill(
                need_bytes - reclaimed, now, cutoff, true);
        }
        reclaimed += _reclaim_near_expiry_from_primary(need_bytes - reclaimed, now,
                                                       cutoff, true);
        if (reclaimed < need_bytes) {
            reclaimed += _reclaim_near_expiry_from_spill(need_bytes - reclaimed, now,
                                                         cutoff, true);
        }
    }

    if (reclaimed < need_bytes) {
        proc_time_i ranked_cutoff = now;
        if ((proc_time_i)900u <= (proc_time_i)(INT32_MAX - now)) {
            ranked_cutoff = now + (proc_time_i)900u;
        } else {
            ranked_cutoff = (proc_time_i)INT32_MAX;
        }
        reclaimed += _reclaim_ranked_from_primary(need_bytes - reclaimed, now,
                                                  ranked_cutoff, true);
        if (reclaimed < need_bytes) {
            reclaimed += _reclaim_ranked_from_spill(need_bytes - reclaimed, now,
                                                    ranked_cutoff, true);
        }
    }
    return reclaimed;
}

size_t
hashtable_reclaim_ttl_pressure_force(size_t need_bytes)
{
    if (need_bytes == 0 || hashtable == NULL) {
        return 0;
    }

    proc_time_i now = time_proc_sec();
    size_t reclaimed = 0;
    bool saw_expired = false;

    reclaimed += _reclaim_expired_from_primary(need_bytes - reclaimed, now,
                                               &saw_expired);
    if (reclaimed < need_bytes) {
        reclaimed += _reclaim_expired_from_spill(need_bytes - reclaimed, now,
                                                 &saw_expired);
    }
    if (reclaimed >= need_bytes) {
        return reclaimed;
    }

    proc_time_i hot_active_until = now;
    if (hot_active_until <=
        (proc_time_i)(INT32_MAX - (proc_time_i)HT_PRESSURE_HOT_ACTIVE_SEC)) {
        hot_active_until += (proc_time_i)HT_PRESSURE_HOT_ACTIVE_SEC;
    } else {
        hot_active_until = (proc_time_i)INT32_MAX;
    }
    __atomic_store_n(&ht_pressure_hot_active_until, hot_active_until,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&ht_pressure_hot_enabled, 1u, __ATOMIC_RELAXED);

    proc_time_i cutoff = now;
    if ((proc_time_i)600u <= (proc_time_i)(INT32_MAX - now)) {
        cutoff = now + (proc_time_i)600u;
    } else {
        cutoff = (proc_time_i)INT32_MAX;
    }
    reclaimed += _pressure_victim_cache_try_reclaim_primary(
        need_bytes - reclaimed, now, cutoff, true);
    if (reclaimed < need_bytes) {
        reclaimed += _pressure_victim_cache_try_reclaim_spill(
            need_bytes - reclaimed, now, cutoff, true);
    }
    reclaimed += _reclaim_ranked_from_primary(need_bytes - reclaimed, now,
                                              cutoff, true);
    if (reclaimed < need_bytes) {
        reclaimed += _reclaim_ranked_from_spill(need_bytes - reclaimed, now,
                                                cutoff, true);
    }
    if (reclaimed < need_bytes) {
        proc_time_i wide_cold_cutoff = now;
        if ((proc_time_i)1800u <= (proc_time_i)(INT32_MAX - now)) {
            wide_cold_cutoff = now + (proc_time_i)1800u;
        } else {
            wide_cold_cutoff = (proc_time_i)INT32_MAX;
        }
        reclaimed += _reclaim_ranked_from_primary(need_bytes - reclaimed, now,
                                                  wide_cold_cutoff, true);
        if (reclaimed < need_bytes) {
            reclaimed += _reclaim_ranked_from_spill(need_bytes - reclaimed, now,
                                                    wide_cold_cutoff, true);
        }
    }
    if (reclaimed < need_bytes) {
        /*
         * Last-resort force mode:
         * under sustained write pressure, near-expiry windows can be empty on
         * long-TTL traces. Expand ranking window to full TTL space while still
         * preferring cold entries.
         */
        proc_time_i full_cutoff = (proc_time_i)INT32_MAX;
        reclaimed += _reclaim_ranked_from_primary(need_bytes - reclaimed, now,
                                                  full_cutoff, true);
        if (reclaimed < need_bytes) {
            reclaimed += _reclaim_ranked_from_spill(need_bytes - reclaimed, now,
                                                    full_cutoff, true);
        }
    }
    if (reclaimed < need_bytes) {
        /*
         * Final fallback when only hot entries remain: allow ranked reclaim
         * without cold filter to unblock reserve and avoid prolonged set-fail
         * cascades. Ranking still prefers earlier expiry first.
         */
        proc_time_i full_cutoff = (proc_time_i)INT32_MAX;
        reclaimed += _reclaim_ranked_from_primary(need_bytes - reclaimed, now,
                                                  full_cutoff, false);
        if (reclaimed < need_bytes) {
            reclaimed += _reclaim_ranked_from_spill(need_bytes - reclaimed, now,
                                                    full_cutoff, false);
        }
    }
    return reclaimed;
}


void
hashtable_stat(int *item_cnt_ptr)
{
    if (item_cnt_ptr != NULL) {
        *item_cnt_ptr = hashtable == NULL ? 0 : (int)hashtable->n_items;
    }
}

void
verify_hashtable(void)
{
    if (hashtable == NULL) {
        return;
    }

    for (size_t i = 0; i < hashtable->n_buckets; i++) {
        struct hashtable_entry *e = &hashtable->table[i];
        uint64_t hv;
        uint32_t log_id;
        uint32_t offset;
        if (!_entry_snapshot(e, &hv, &log_id, &offset, NULL)) {
            continue;
        }
        ASSERT(_entry_item_by_addr(log_id, offset) != NULL);
    }
}
