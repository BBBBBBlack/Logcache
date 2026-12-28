#include "mlog.h"
#include "constant.h"
#include "ehr.h"
#include "hashtable.h"
#include "learnedindex.h"
#include "background.h"

#include <cc_debug.h>
#include <cc_mm.h>
#include <cc_option.h>
#include <cc_util.h>

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <sysexits.h>

#define XXH_INLINE_ALL
#include <hash/xxhash.h>

#define MLOG_MODULE_NAME "storage::mlog"

mlog_heapinfo_st heap;
mlog_options_st *mlog_options = NULL;
mlog_metrics_st *mlog_metrics = NULL;
mlog_perttl_metrics_st *mlog_perttl_metrics = NULL;

bool use_cas = false;
pthread_t bg_tid;
volatile bool stop = false;

static bool    mlog_initialized     = false;
static size_t *log_capacity_bytes   = NULL;
static size_t  backup_capacity_bytes = 0;
static size_t  backup_capacity_floor_bytes = 0;
static size_t  heap_used_bytes       = 0;
static uint32_t mlog_fast_reader_guard = 0;
static __thread uint32_t mlog_fast_reader_guard_depth = 0;
static bool mlog_fast_reader_guard_runtime_enabled = false;
static bool mlog_single_front_thread = false;
static uint64_t g_mlog_gc_total_runs = 0;
static uint64_t g_mlog_gc_total_moved_items = 0;
static uint64_t g_mlog_gc_total_deleted_items = 0;
static uint64_t g_mlog_gc_total_moved_bytes = 0;
static uint64_t g_mlog_gc_total_reclaimed_bytes = 0;
static pthread_rwlock_t heap_rwlock;
static pthread_mutex_t base_guard_mtx;
static bool heap_rwlock_ready = false;
static __thread uint32_t heap_rdlock_depth = 0;

#ifndef MLOG_FAST_READER_GUARD
#define MLOG_FAST_READER_GUARD 1
#endif

typedef enum {
    ALLOC_FAIL_INVALID = 0,
    ALLOC_FAIL_GC_BUSY = 1,
    ALLOC_FAIL_LOCK_BUSY = 2,
    ALLOC_FAIL_NO_SPACE = 3,
} alloc_fail_reason_e;

static uint64_t alloc_no_space_log_emit = 0;

#define GC_BACKUP_FIT_CACHE_SLOTS 64u
#define SELECTIVE_COMPACT_MAX_CANDIDATES 2048u
#define SELECTIVE_COMPACT_TTL_WINDOW_TINY_SEC 300u
#define SELECTIVE_COMPACT_TTL_WINDOW_SMALL_SEC 1800u
#define SELECTIVE_COMPACT_TTL_WINDOW_MEDIUM_SEC 3600u
#define SELECTIVE_COMPACT_TTL_WINDOW_LARGE_SEC 21600u
#define SELECTIVE_COMPACT_TTL_WINDOW_XXLARGE_HEAP_MIN ((size_t)(96ULL << 30))
#define SELECTIVE_COMPACT_TTL_WINDOW_XLARGE_HEAP_MIN ((size_t)(32ULL << 30))
#define SELECTIVE_COMPACT_TTL_WINDOW_XLARGE_CAP_SEC 1800u
#define SELECTIVE_COMPACT_TTL_WINDOW_LARGE_CAP_SEC 300u

struct gc_backup_fit_cache_entry {
    uint32_t log_id;
    uint32_t stop_offset;
    uint32_t live_bytes;
    uint32_t n_log;
    size_t cap;
    size_t backup_cap;
    size_t used_bytes;
    uint8_t fit;
    uint8_t valid;
};

static __thread struct gc_backup_fit_cache_entry
    g_gc_backup_fit_cache[GC_BACKUP_FIT_CACHE_SLOTS];

struct selective_compact_candidate {
    uint32_t offset;
    uint32_t it_sz;
    uint32_t exp_time;
    bool near_window;
};

/*
 * Avoid large per-call stack frames in hot compact paths.
 * Reuse per-thread candidate buffers instead of allocating ~64 KiB on stack.
 */
static __thread struct selective_compact_candidate
    g_selective_compact_candidates[SELECTIVE_COMPACT_MAX_CANDIDATES];
static __thread struct selective_compact_candidate
    g_selective_compact_selected[SELECTIVE_COMPACT_MAX_CANDIDATES];

static inline uint64_t
_mlog_xxh64_8_seed0(uint64_t x)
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
_mlog_item_key_hash64(const struct item *it)
{
    const char *key = it->end + it->olen;
    if (it->klen == sizeof(uint64_t)) {
        uint64_t bits = 0;
        cc_memcpy(&bits, key, sizeof(uint64_t));
        return _mlog_xxh64_8_seed0(bits);
    }
    return XXH64(key, (size_t)it->klen, 0);
}

void
mlog_debug_emit_gc_summary(void)
{
    uint64_t gc_runs =
        __atomic_load_n(&g_mlog_gc_total_runs, __ATOMIC_RELAXED);
    uint64_t moved_items =
        __atomic_load_n(&g_mlog_gc_total_moved_items, __ATOMIC_RELAXED);
    uint64_t deleted_items =
        __atomic_load_n(&g_mlog_gc_total_deleted_items, __ATOMIC_RELAXED);
    uint64_t moved_bytes =
        __atomic_load_n(&g_mlog_gc_total_moved_bytes, __ATOMIC_RELAXED);
    uint64_t reclaimed_bytes =
        __atomic_load_n(&g_mlog_gc_total_reclaimed_bytes, __ATOMIC_RELAXED);
    double lbmr = 0.0;
    double gc_efficiency = 0.0;

    if (reclaimed_bytes != 0) {
        lbmr = (double)moved_bytes / (double)reclaimed_bytes;
        gc_efficiency =
            (double)reclaimed_bytes / (double)(moved_bytes + reclaimed_bytes);
    }

    printf("mlog gc summary: runs=%" PRIu64
           " moved_items=%" PRIu64
           " deleted_items=%" PRIu64
           " moved_bytes=%" PRIu64
           " reclaimed_bytes=%" PRIu64
           " live_bytes_moved_per_reclaimed_byte=%.6f"
           " gc_efficiency=%.6f\n",
           gc_runs, moved_items, deleted_items, moved_bytes, reclaimed_bytes,
           lbmr, gc_efficiency);
}

static inline bool
_selective_compact_candidate_better(const struct selective_compact_candidate *a,
                                    const struct selective_compact_candidate *b)
{
    if (a->near_window != b->near_window) {
        return a->near_window && !b->near_window;
    }
    if (a->exp_time != b->exp_time) {
        return a->exp_time < b->exp_time;
    }
    if (a->it_sz != b->it_sz) {
        return a->it_sz > b->it_sz;
    }
    return a->offset < b->offset;
}

static inline bool
_selective_compact_candidate_worse(const struct selective_compact_candidate *a,
                                   const struct selective_compact_candidate *b)
{
    return _selective_compact_candidate_better(b, a);
}

static inline void
_selective_compact_candidate_swap(struct selective_compact_candidate *a,
                                  struct selective_compact_candidate *b)
{
    struct selective_compact_candidate tmp = *a;
    *a = *b;
    *b = tmp;
}

static inline void
_selective_compact_heap_sift_up(struct selective_compact_candidate *cands,
                                size_t idx)
{
    while (idx > 0) {
        size_t parent = (idx - 1u) >> 1u;
        if (!_selective_compact_candidate_worse(&cands[idx], &cands[parent])) {
            break;
        }
        _selective_compact_candidate_swap(&cands[idx], &cands[parent]);
        idx = parent;
    }
}

static inline void
_selective_compact_heap_sift_down(struct selective_compact_candidate *cands,
                                  size_t n_cands, size_t idx)
{
    for (;;) {
        size_t left = (idx << 1u) + 1u;
        if (left >= n_cands) {
            break;
        }
        size_t worst = idx;
        if (_selective_compact_candidate_worse(&cands[left], &cands[worst])) {
            worst = left;
        }
        size_t right = left + 1u;
        if (right < n_cands &&
            _selective_compact_candidate_worse(&cands[right], &cands[worst])) {
            worst = right;
        }
        if (worst == idx) {
            break;
        }
        _selective_compact_candidate_swap(&cands[idx], &cands[worst]);
        idx = worst;
    }
}

static inline void
_selective_compact_candidate_push(struct selective_compact_candidate *cands,
                                  size_t *n_cands,
                                  const struct selective_compact_candidate *cand)
{
    if (*n_cands < (size_t)SELECTIVE_COMPACT_MAX_CANDIDATES) {
        size_t idx = *n_cands;
        cands[idx] = *cand;
        (*n_cands)++;
        _selective_compact_heap_sift_up(cands, idx);
        return;
    }

    /* root keeps the worst retained candidate */
    if (_selective_compact_candidate_better(cand, &cands[0])) {
        cands[0] = *cand;
        _selective_compact_heap_sift_down(cands, *n_cands, 0);
    }
}

static int
_selective_compact_candidate_cmp(const void *a, const void *b)
{
    const struct selective_compact_candidate *ca =
        (const struct selective_compact_candidate *)a;
    const struct selective_compact_candidate *cb =
        (const struct selective_compact_candidate *)b;
    if (_selective_compact_candidate_better(ca, cb)) {
        return -1;
    }
    if (_selective_compact_candidate_better(cb, ca)) {
        return 1;
    }
    return 0;
}

static int
_selective_compact_offset_cmp(const void *a, const void *b)
{
    const struct selective_compact_candidate *ca =
        (const struct selective_compact_candidate *)a;
    const struct selective_compact_candidate *cb =
        (const struct selective_compact_candidate *)b;
    if (ca->offset < cb->offset) {
        return -1;
    }
    if (ca->offset > cb->offset) {
        return 1;
    }
    return 0;
}

bool
mlog_effective_no_gc_fast(void)
{
    if (mlog_options == NULL) {
        return false;
    }
    return option_uint(&mlog_options->mlog_n_max_gc) == 0;
}

bool
mlog_fast_reader_guard_enabled(void)
{
#if !MLOG_FAST_READER_GUARD
    return false;
#else
    return mlog_fast_reader_guard_runtime_enabled;
#endif
}

void
mlog_fast_reader_guard_enter(void)
{
    if (!mlog_fast_reader_guard_runtime_enabled) {
        return;
    }
    if (mlog_fast_reader_guard_depth++ == 0) {
        __atomic_store_n(&mlog_fast_reader_guard, 1, __ATOMIC_RELEASE);
    }
}

void
mlog_fast_reader_guard_leave(void)
{
    if (!mlog_fast_reader_guard_runtime_enabled) {
        return;
    }
    if (mlog_fast_reader_guard_depth == 0) {
        return;
    }
    if (--mlog_fast_reader_guard_depth == 0) {
        __atomic_store_n(&mlog_fast_reader_guard, 0, __ATOMIC_RELEASE);
    }
}

uint32_t
mlog_fast_reader_guard_count(void)
{
    return __atomic_load_n(&mlog_fast_reader_guard, __ATOMIC_ACQUIRE);
}

static inline bool
_mlog_log_has_active_refs(struct mlog *log)
{
    if (log == NULL) {
        return false;
    }
    if (__atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED) > 0 ||
        __atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED) > 0) {
        return true;
    }
    return mlog_fast_reader_guard_count() > 0;
}

static inline bool
_mlog_backup_has_active_refs(struct mlog *backup)
{
    if (backup == NULL) {
        return false;
    }
    if (__atomic_load_n(&backup->r_refcount, __ATOMIC_RELAXED) > 0 ||
        __atomic_load_n(&backup->w_refcount, __ATOMIC_RELAXED) > 0) {
        return true;
    }
    return mlog_fast_reader_guard_count() > 0;
}

static inline void
_mlog_rref_inc(struct mlog *log)
{
    if (log == NULL) {
        return;
    }
    __atomic_fetch_add(&log->r_refcount, 1, __ATOMIC_RELAXED);
}

static inline void
_mlog_rref_dec(struct mlog *log)
{
    if (log == NULL) {
        return;
    }
    __atomic_fetch_sub(&log->r_refcount, 1, __ATOMIC_RELAXED);
}

static inline proc_time_fine_i
_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (proc_time_fine_i)ts.tv_sec * 1000000LL +
           (proc_time_fine_i)(ts.tv_nsec / 1000);
}

static inline void
_prefault_pages(uint8_t *base, size_t len)
{
    if (base == NULL || len == 0) {
        return;
    }
    long page_sz = sysconf(_SC_PAGESIZE);
    size_t step = (page_sz > 0) ? (size_t)page_sz : (size_t)4096;
#ifdef MADV_POPULATE_WRITE
    uintptr_t addr = (uintptr_t)base;
    uintptr_t page_mask = step - 1u;
    uintptr_t aligned_addr = addr & ~page_mask;
    size_t lead = (size_t)(addr - aligned_addr);
    size_t adv_len = len + lead;
    size_t rem = adv_len % step;
    if (rem != 0) {
        adv_len += (step - rem);
    }
    if (adv_len >= len) {
        if (madvise((void *)aligned_addr, adv_len, MADV_POPULATE_WRITE) == 0) {
            return;
        }
    }
#endif
    for (size_t off = 0; off < len; off += step) {
        base[off] = 0;
    }
    base[len - 1] = 0;
}

static inline size_t
_prefault_cap_for_single_front(void)
{
    if (!mlog_single_front_thread) {
        return 0;
    }

    /*
     * Full prefault on very large heaps can dominate startup time and depress
     * end-to-end replay throughput. Keep only a bounded prefix warm there.
     */
    if (heap.heap_size >= (size_t)(96ULL << 30)) {
        return (size_t)(3072ULL * MiB);
    }
    if (heap.heap_size >= (size_t)(32ULL << 30)) {
        return (size_t)(512ULL * MiB);
    }
    if (heap.heap_size >= (size_t)(8ULL << 30)) {
        return (size_t)(128ULL * MiB);
    }
    if (heap.heap_size >= (size_t)(4ULL << 30)) {
        return (size_t)(4ULL * MiB);
    }
    if (heap.heap_size >= (size_t)(2ULL << 30)) {
        return (size_t)(2ULL * MiB);
    }
    return SIZE_MAX;
}

static inline size_t
_prefault_cap_for_expand_single_front(void)
{
    if (!mlog_single_front_thread) {
        return 0;
    }
    if (heap.heap_size >= (size_t)(96ULL << 30)) {
        return (size_t)(256ULL * MiB);
    }
    if (heap.heap_size >= (size_t)(32ULL << 30)) {
        return (size_t)(128ULL * MiB);
    }
    if (heap.heap_size >= (size_t)(8ULL << 30)) {
        return (size_t)(64ULL * MiB);
    }
    return (size_t)(16ULL * MiB);
}

static inline void
_prefault_log_prefix(uint8_t *base, size_t len, size_t prefault_cap)
{
    if (!mlog_single_front_thread || base == NULL || len == 0) {
        return;
    }

    size_t prefault_len = len;
    if (prefault_cap != SIZE_MAX && prefault_len > prefault_cap) {
        prefault_len = prefault_cap;
    }
    _prefault_pages(base, prefault_len);
}

static inline size_t
_item_alloc_size(const struct item *it)
{
    return item_size(it->klen, it->vlen, it->olen);
}

static inline size_t
_min_size(size_t a, size_t b)
{
    return a < b ? a : b;
}

/*
 * item/log offsets are persisted in uint32_t fields (log->write_offset and
 * hashtable entry offsets). Guard allocator write-offset arithmetic from
 * wraparound; capacity itself can be larger and GC compaction will keep
 * effective write offsets below this bound.
 */
#define MLOG_LOG_CAP_GUARD_BYTES (1 * MiB)

static inline size_t
_log_cap_hard_limit(void)
{
    size_t hard = (size_t)UINT32_MAX;
    if (hard > (size_t)MLOG_LOG_CAP_GUARD_BYTES) {
        hard -= (size_t)MLOG_LOG_CAP_GUARD_BYTES;
    }
    if (hard < (size_t)INITIAL_LOG_SIZE) {
        hard = (size_t)INITIAL_LOG_SIZE;
    }
    return align_to_8byte(hard);
}

static inline size_t
_log_gc_safe_cap_limit(void)
{
    /*
     * GC relocation swaps one log with backup; to guarantee backup can grow to
     * the log size under fixed total heap, each log must stay <= ~half heap.
     */
    size_t lim = heap.heap_size >> 1;
    size_t min_lim = (size_t)INITIAL_LOG_SIZE;
    if (lim < min_lim) {
        lim = min_lim;
    }
    return lim;
}

static void
_mlog_diag_emit_if_due(proc_time_i now)
{
    (void)now;
}

static inline void
_mlog_diag_note_alloc_fail(alloc_fail_reason_e reason, uint32_t log_id)
{
    (void)reason;
    (void)log_id;
}

static inline void
_mlog_diag_note_alloc_expand_result(bool ok)
{
    (void)ok;
}

static inline void
_mlog_diag_note_alloc_no_space_detail(size_t req_sz, size_t cap, uint32_t offset)
{
    (void)req_sz;
    (void)cap;
    (void)offset;
}

typedef enum {
    BACKUP_ENSURE_OK = 0,
    BACKUP_ENSURE_FAIL_CAP_LIMIT,
    BACKUP_ENSURE_FAIL_REF_BUSY,
    BACKUP_ENSURE_FAIL_HEAP,
    BACKUP_ENSURE_FAIL_ALLOC,
} backup_ensure_result_e;

static inline const char *
_backup_ensure_reason_str(backup_ensure_result_e r)
{
    switch (r) {
    case BACKUP_ENSURE_OK:
        return "ok";
    case BACKUP_ENSURE_FAIL_CAP_LIMIT:
        return "cap_limit";
    case BACKUP_ENSURE_FAIL_REF_BUSY:
        return "ref_busy";
    case BACKUP_ENSURE_FAIL_HEAP:
        return "heap";
    case BACKUP_ENSURE_FAIL_ALLOC:
        return "alloc";
    default:
        return "unknown";
    }
}

/*
 * Emergency reclaim for GC backup expansion: under heap lock, shrink a few
 * non-target logs with large slack so backup expansion can proceed.
 */
#define GC_BACKUP_ENSURE_SHRINK_MAX_TRIES 4u
#define GC_BACKUP_ENSURE_SHRINK_STRICT_MAX_UTIL_PCT 40u
#define GC_BACKUP_ENSURE_SHRINK_MAX_UTIL_PCT 65u
#define GC_BACKUP_ENSURE_SHRINK_STRICT_MIN_RECLAIM (8 * MiB)
#define GC_BACKUP_ENSURE_SHRINK_MIN_RECLAIM (1 * MiB)
#define GC_BACKUP_ENSURE_SHRINK_HEADROOM (64 * KiB)

#define LOG_INIT_CAP_SINGLE_THREAD_DIV 4u
#define LOG_INIT_CAP_SINGLE_THREAD_MIN (8 * MiB)
#define LOG_INIT_CAP_SINGLE_THREAD_LARGE_HEAP_MIN (1024 * MiB)
#define LOG_INIT_CAP_SINGLE_THREAD_MAX ((size_t)8ULL * (size_t)GiB)
#define LOG_SINGLE_THREAD_LARGE_HEAP_MIN ((size_t)32ULL * (size_t)GiB)
#define LOG_SINGLE_THREAD_MAX_BYTES_PER_LOG ((size_t)2ULL * (size_t)GiB)
#define LOG_SINGLE_THREAD_MIN_LOGS_FLOOR 16u
#define LOG_SINGLE_THREAD_MIN_LOGS_CEIL 256u
#define LOG_EXPAND_BY_SIZE_AMORTIZE_SHIFT 2u
#define LOG_EXPAND_BY_SIZE_MIN_GROW (16 * MiB)
#define LOG_EXPAND_BY_SIZE_MAX_GROW_DEFAULT ((size_t)512ULL * (size_t)MiB)
#define LOG_EXPAND_BY_SIZE_MAX_GROW_LARGE_HEAP ((size_t)1024ULL * (size_t)MiB)
#define LOG_EXPAND_BY_SIZE_MAX_GROW_XXL_HEAP ((size_t)2048ULL * (size_t)MiB)
#define LOG_EXPAND_BY_SIZE_LARGE_HEAP_MIN ((size_t)32ULL * (size_t)GiB)
#define LOG_EXPAND_BY_SIZE_XXL_HEAP_MIN ((size_t)96ULL * (size_t)GiB)

static inline size_t
_log_expand_by_size_max_grow(void)
{
    if (!mlog_single_front_thread) {
        return (size_t)LOG_EXPAND_BY_SIZE_MAX_GROW_DEFAULT;
    }
    if (heap.heap_size >= LOG_EXPAND_BY_SIZE_XXL_HEAP_MIN) {
        return (size_t)LOG_EXPAND_BY_SIZE_MAX_GROW_XXL_HEAP;
    }
    if (heap.heap_size >= LOG_EXPAND_BY_SIZE_LARGE_HEAP_MIN) {
        return (size_t)LOG_EXPAND_BY_SIZE_MAX_GROW_LARGE_HEAP;
    }
    return (size_t)LOG_EXPAND_BY_SIZE_MAX_GROW_DEFAULT;
}

static bool
_shrink_log_for_backup_locked(uint32_t log_id, size_t target_cap, proc_time_i now,
                              size_t *freed_bytes)
{
    if (log_id >= heap.n_log || heap.mlogs == NULL || log_capacity_bytes == NULL) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (pthread_rwlock_trywrlock(&log->rwlock) != 0) {
        return false;
    }
    if (log->accessible == 0 ||
        __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0 ||
        __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0) {
        pthread_rwlock_unlock(&log->rwlock);
        return false;
    }
    if (_mlog_log_has_active_refs(log)) {
        pthread_rwlock_unlock(&log->rwlock);
        return false;
    }

    size_t cap = log_capacity_bytes[log_id];
    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    if (target_cap < (size_t)INITIAL_LOG_SIZE) {
        target_cap = (size_t)INITIAL_LOG_SIZE;
    }
    if (target_cap < (size_t)woff || target_cap >= cap) {
        pthread_rwlock_unlock(&log->rwlock);
        return false;
    }

    size_t delta = cap - target_cap;
    if (delta == 0) {
        pthread_rwlock_unlock(&log->rwlock);
        return false;
    }

    __atomic_store_n(&log->base_relocating, 1, __ATOMIC_RELEASE);
    if (_mlog_log_has_active_refs(log)) {
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        return false;
    }
    uint8_t *old_base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    mlog_base_guard_lock();
    uint8_t *tmp = cc_realloc(old_base, target_cap);
    if (tmp == NULL) {
        mlog_base_guard_unlock();
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        return false;
    }

    __atomic_store_n(&log->base, tmp, __ATOMIC_RELEASE);
    mlog_base_guard_unlock();
    log_capacity_bytes[log_id] = target_cap;
    heap_used_bytes -= delta;
    log->last_expansion_at[0] = log->last_expansion_at[1];
    log->last_expansion_at[1] = now;
    __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&log->rwlock);
    if (freed_bytes != NULL) {
        *freed_bytes = delta;
    }
    return true;
}

static size_t
_reclaim_for_backup_expand_locked(uint32_t avoid_log_id, size_t min_reclaim)
{
    if (min_reclaim == 0 || heap.mlogs == NULL || log_capacity_bytes == NULL) {
        return 0;
    }
    if (!mlog_single_front_thread) {
        return 0;
    }
    uint32_t attempted[GC_BACKUP_ENSURE_SHRINK_MAX_TRIES];
    uint32_t attempted_cnt = 0;
    size_t reclaimed = 0;
    proc_time_i now = time_proc_sec();

    for (uint32_t pass = 0; pass < 2 && attempted_cnt < GC_BACKUP_ENSURE_SHRINK_MAX_TRIES;
         pass++) {
        uint32_t util_limit = (pass == 0) ? GC_BACKUP_ENSURE_SHRINK_STRICT_MAX_UTIL_PCT
                                          : GC_BACKUP_ENSURE_SHRINK_MAX_UTIL_PCT;
        size_t min_reclaim_cand = (pass == 0) ? (size_t)GC_BACKUP_ENSURE_SHRINK_STRICT_MIN_RECLAIM
                                              : (size_t)GC_BACKUP_ENSURE_SHRINK_MIN_RECLAIM;

        while (attempted_cnt < GC_BACKUP_ENSURE_SHRINK_MAX_TRIES &&
               reclaimed < min_reclaim) {
            uint32_t best_log = UINT32_MAX;
            size_t best_target = 0;
            size_t best_reclaim = 0;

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

                struct mlog *cand = &heap.mlogs[i];
                if (cand->accessible == 0 ||
                    __atomic_load_n(&cand->gc_in_progress, __ATOMIC_RELAXED) != 0 ||
                    __atomic_load_n(&cand->base_relocating, __ATOMIC_RELAXED) != 0) {
                    continue;
                }

                size_t cap_i = log_capacity_bytes[i];
                if (cap_i <= ((size_t)INITIAL_LOG_SIZE * 8)) {
                    continue;
                }
                uint32_t woff =
                    __atomic_load_n(&cand->write_offset, __ATOMIC_RELAXED);
                if ((size_t)woff >= cap_i) {
                    continue;
                }

                uint32_t util_pct = (uint32_t)(((uint64_t)woff * 100ULL) /
                                               (uint64_t)cap_i);
                if (util_pct > util_limit) {
                    continue;
                }

                size_t target_i =
                    align_to_8byte((size_t)woff + (size_t)GC_BACKUP_ENSURE_SHRINK_HEADROOM);
                if (target_i < (size_t)INITIAL_LOG_SIZE) {
                    target_i = (size_t)INITIAL_LOG_SIZE;
                }
                if (target_i >= cap_i) {
                    continue;
                }

                size_t reclaim_i = cap_i - target_i;
                if (reclaim_i < min_reclaim_cand) {
                    continue;
                }
                if (reclaim_i > best_reclaim) {
                    best_reclaim = reclaim_i;
                    best_target = target_i;
                    best_log = i;
                }
            }

            if (best_log == UINT32_MAX) {
                break;
            }

            attempted[attempted_cnt++] = best_log;
            size_t freed = 0;
            if (_shrink_log_for_backup_locked(best_log, best_target, now, &freed) &&
                freed > 0) {
                if (reclaimed < SIZE_MAX - freed) {
                    reclaimed += freed;
                } else {
                    reclaimed = SIZE_MAX;
                }
            }
        }
    }

    return reclaimed;
}

static backup_ensure_result_e
_ensure_backup_capacity_gc(uint32_t log_id, size_t needed)
{
    size_t log_cap = log_capacity_bytes != NULL ? log_capacity_bytes[log_id] : 0;
    size_t max_backup = 0;
    size_t hard_cap = _log_cap_hard_limit();

    if (heap.heap_size > log_cap) {
        max_backup = heap.heap_size - log_cap;
    }
    if (max_backup > hard_cap) {
        max_backup = hard_cap;
    }
    if (needed > max_backup) {
        return BACKUP_ENSURE_FAIL_CAP_LIMIT;
    }

    if (needed <= backup_capacity_bytes) {
        return BACKUP_ENSURE_OK;
    }

    pthread_rwlock_wrlock(&heap_rwlock);
    pthread_rwlock_wrlock(&heap.backup_mlog->rwlock);
    __atomic_store_n(&heap.backup_mlog->base_relocating, 1, __ATOMIC_RELEASE);
    proc_time_fine_i wait_deadline = _mono_us() + 500000;
    while (_mlog_backup_has_active_refs(heap.backup_mlog)) {
        if (_mono_us() >= wait_deadline) {
            __atomic_store_n(&heap.backup_mlog->base_relocating, 0, __ATOMIC_RELEASE);
            pthread_rwlock_unlock(&heap.backup_mlog->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return BACKUP_ENSURE_FAIL_REF_BUSY;
        }
        usleep(20);
    }
    if (_mlog_backup_has_active_refs(heap.backup_mlog)) {
        __atomic_store_n(&heap.backup_mlog->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&heap.backup_mlog->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return BACKUP_ENSURE_FAIL_REF_BUSY;
    }

    size_t new_cap = needed;
    size_t delta = new_cap - backup_capacity_bytes;
    size_t used = heap_used_bytes;
    size_t free_heap = (used < heap.heap_size) ? (heap.heap_size - used) : 0;
    if (delta > free_heap) {
        size_t short_by = delta - free_heap;
        (void)_reclaim_for_backup_expand_locked(log_id, short_by);
        used = heap_used_bytes;
        free_heap = (used < heap.heap_size) ? (heap.heap_size - used) : 0;
        if (delta > free_heap) {
            __atomic_store_n(&heap.backup_mlog->base_relocating, 0, __ATOMIC_RELEASE);
            pthread_rwlock_unlock(&heap.backup_mlog->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return BACKUP_ENSURE_FAIL_HEAP;
        }
    }

    uint8_t *backup_base = __atomic_load_n(&heap.backup_mlog->base, __ATOMIC_ACQUIRE);
    mlog_base_guard_lock();
    uint8_t *tmp = cc_realloc(backup_base, new_cap);
    if (tmp == NULL) {
        mlog_base_guard_unlock();
        __atomic_store_n(&heap.backup_mlog->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&heap.backup_mlog->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return BACKUP_ENSURE_FAIL_ALLOC;
    }

    __atomic_store_n(&heap.backup_mlog->base, tmp, __ATOMIC_RELEASE);
    mlog_base_guard_unlock();
    heap_used_bytes += delta;
    backup_capacity_bytes = new_cap;
    __atomic_store_n(&heap.backup_mlog->base_relocating, 0, __ATOMIC_RELEASE);
    pthread_rwlock_unlock(&heap.backup_mlog->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return BACKUP_ENSURE_OK;
}

static void
_try_restore_backup_floor_gc(uint32_t log_id)
{
    if (heap.backup_mlog == NULL || backup_capacity_floor_bytes == 0) {
        return;
    }
    if (log_id >= heap.n_log || log_capacity_bytes == NULL) {
        return;
    }
    if (backup_capacity_bytes >= backup_capacity_floor_bytes) {
        return;
    }

    size_t log_cap = log_capacity_bytes[log_id];
    size_t max_backup = (heap.heap_size > log_cap) ? (heap.heap_size - log_cap) : 0;
    size_t hard_cap = _log_cap_hard_limit();
    if (max_backup > hard_cap) {
        max_backup = hard_cap;
    }
    size_t target = backup_capacity_floor_bytes;
    if (target > max_backup) {
        target = max_backup;
    }
    if (target <= backup_capacity_bytes) {
        return;
    }

    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return;
    }
    if (pthread_rwlock_trywrlock(&heap.backup_mlog->rwlock) != 0) {
        pthread_rwlock_unlock(&heap_rwlock);
        return;
    }

    if (target > backup_capacity_bytes) {
        if (!_mlog_backup_has_active_refs(heap.backup_mlog)) {
            size_t delta = target - backup_capacity_bytes;
            size_t used = heap_used_bytes;
            size_t free_heap = (used < heap.heap_size) ? (heap.heap_size - used) : 0;
            if (delta <= free_heap) {
                __atomic_store_n(&heap.backup_mlog->base_relocating, 1, __ATOMIC_RELEASE);
                if (!_mlog_backup_has_active_refs(heap.backup_mlog)) {
                    uint8_t *base =
                        __atomic_load_n(&heap.backup_mlog->base, __ATOMIC_ACQUIRE);
                    mlog_base_guard_lock();
                    uint8_t *tmp = cc_realloc(base, target);
                    if (tmp != NULL) {
                        __atomic_store_n(&heap.backup_mlog->base, tmp, __ATOMIC_RELEASE);
                        heap_used_bytes += delta;
                        backup_capacity_bytes = target;
                    }
                    mlog_base_guard_unlock();
                }
                __atomic_store_n(&heap.backup_mlog->base_relocating, 0, __ATOMIC_RELEASE);
            }
        }
    }

    pthread_rwlock_unlock(&heap.backup_mlog->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
}

static inline size_t
_gc_backup_need_estimate_from_live(uint32_t stop_offset, size_t cap,
                                   uint32_t live_u32)
{
    size_t stop_need = (size_t)stop_offset;
    if (stop_need > cap) {
        stop_need = cap;
    }
    if (stop_need == 0) {
        return 0;
    }

    size_t live_need = (size_t)live_u32;
    if (live_need > stop_need) {
        live_need = stop_need;
    }
    size_t live_raw_need = live_need;

    /*
     * Estimate backup space from live bytes with a bounded safety cushion,
     * but keep a conservative lower bound to avoid overly optimistic probes.
     */
    size_t cushion = live_need >> 3; /* +12.5% */
    if (cushion < (64 * KiB)) {
        cushion = (64 * KiB);
    }
    if (cushion > (8 * MiB)) {
        cushion = (8 * MiB);
    }
    if (live_need <= SIZE_MAX - cushion) {
        live_need += cushion;
    } else {
        live_need = SIZE_MAX;
    }

    size_t floor_need = stop_need >> 1; /* default: at least 50% of scanned bytes */
    uint32_t live_pct = 100u;
    if (stop_need > 0) {
        live_pct = (live_raw_need >= stop_need)
                       ? 100u
                       : (uint32_t)(((uint64_t)live_raw_need * 100ULL) /
                                    (uint64_t)stop_need);
    }

    /*
     * For very large sparse logs, a 50% floor can permanently pred-abort GC
     * even when real live bytes are much lower. Relax the floor only on these
     * logs to give GC a chance without perturbing small/medium logs.
     */
    if (cap >= ((size_t)1024 * (size_t)MiB) &&
        stop_need >= ((size_t)512 * (size_t)MiB)) {
        if (live_pct <= 12u) {
            size_t sparse_floor = stop_need >> 3; /* 12.5% */
            if (sparse_floor < floor_need) {
                floor_need = sparse_floor;
            }
        } else if (live_pct <= 20u) {
            size_t sparse_floor = stop_need >> 2; /* 25% */
            if (sparse_floor < floor_need) {
                floor_need = sparse_floor;
            }
        }
    }
    size_t need = live_need;
    if (need < floor_need) {
        need = floor_need;
    }
    if (need > stop_need) {
        need = stop_need;
    }

    return align_to_8byte(need);
}

static inline size_t
_gc_backup_need_estimate(uint32_t log_id, uint32_t stop_offset, size_t cap)
{
    uint32_t live_u32 =
        __atomic_load_n(&heap.mlogs[log_id].live_bytes, __ATOMIC_RELAXED);
    return _gc_backup_need_estimate_from_live(stop_offset, cap, live_u32);
}

static bool
_wait_refcnt_zero(struct mlog *log, uint32_t log_id)
{
    proc_time_fine_i wait_start_us = _mono_us();
    while (_mlog_log_has_active_refs(log)) {
        if ((_mono_us() - wait_start_us) >=
            (proc_time_fine_i)LOG_GC_WAIT_REF_TIMEOUT * 1000000LL) {
            log_warn("mlog reclaim wait ref timeout log=%u w_refcount=%u r_refcount=%u",
                     log_id,
                     __atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED),
                     __atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED));
            return false;
        }
        usleep(50);
    }
    return true;
}

void
mlog_setup(mlog_options_st *options, mlog_metrics_st *metrics)
{
    log_info("set up the %s module", MLOG_MODULE_NAME);

    if (mlog_initialized) {
        log_warn("%s has already been set up, re-creating", MLOG_MODULE_NAME);
        mlog_teardown();
    }

    if (options == NULL) {
        log_crit("no option is provided for mlog initialization");
        exit(EX_CONFIG);
    }

    mlog_options = options;
    mlog_metrics = metrics;
    mlog_single_front_thread = (option_uint(&mlog_options->n_thread) <= 1);
    __atomic_store_n(&g_mlog_gc_total_runs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mlog_gc_total_moved_items, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mlog_gc_total_deleted_items, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mlog_gc_total_moved_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mlog_gc_total_reclaimed_bytes, 0, __ATOMIC_RELAXED);


    uint32_t requested_n_log = (uint32_t)option_uint(&mlog_options->mlog_number);
    heap.n_log = requested_n_log;
    heap.heap_size = (size_t)option_uint(&mlog_options->mlog_heap_mem);
    heap.poolpath = option_str(&mlog_options->datapool);
    heap.poolname = option_str(&mlog_options->datapool_name);
    heap.pool = NULL;
    heap.time_started = time_proc_sec();
    __atomic_store_n(&heap.mlog_in_GC, UINT32_MAX, __ATOMIC_RELAXED); // no log is in GC initially

    if (heap.n_log == 0) {
        log_crit("mlog_number must be > 0");
        exit(EX_CONFIG);
    }
    if (mlog_single_front_thread && heap.heap_size > 0) {
        /*
         * Keep enough logs on replay heaps so GC/eviction granularity does not
         * become too coarse (which hurts long-run miss ratio), while still
         * capping pathological over-sharding on very small heaps.
         */
        size_t min_bytes_per_log = (size_t)(256ULL << 20); /* 256 MiB */
        if (heap.heap_size <= (size_t)(512ULL << 20)) {
            min_bytes_per_log = (size_t)(8ULL << 20); /* 8 MiB */
        } else if (heap.heap_size <= (size_t)(2ULL << 30)) {
            /*
             * Small replay heaps are sensitive to per-log hot-spotting when we
             * collapse too aggressively to 4 logs. Allow moderately finer
             * sharding so foreground reclaim/placement has more choices.
             */
            min_bytes_per_log = (size_t)(64ULL << 20); /* 64 MiB */
        }
        uint32_t max_logs_by_heap =
            (uint32_t)(heap.heap_size / min_bytes_per_log);
        if (max_logs_by_heap < 4u) {
            max_logs_by_heap = 4u;
        }
        if (heap.n_log > max_logs_by_heap) {
            log_info("mlog single-thread replay n_log adjust: requested=%" PRIu32
                     " adjusted=%" PRIu32 " heap=%zu",
                     requested_n_log, max_logs_by_heap, heap.heap_size);
            heap.n_log = max_logs_by_heap;
        }
        /*
         * Medium-large replay heaps are get-heavy enough that over-sharding
         * hurts locality, but not large enough to need 20 independent logs for
         * miss-ratio protection. Keep very large heaps unchanged; trace50-like
         * profiles lose miss ratio when collapsed this aggressively.
         */
        uint32_t locality_cap = 0;
        if (heap.heap_size >= (size_t)(40ULL << 30) &&
            heap.heap_size < (size_t)(48ULL << 30)) {
            locality_cap = 9u;
        } else if (heap.heap_size >= (size_t)(28ULL << 30) &&
                   heap.heap_size < (size_t)(40ULL << 30)) {
            locality_cap = 6u;
        } else if (heap.heap_size >= (size_t)(7ULL << 30) &&
                   heap.heap_size < (size_t)(10ULL << 30)) {
            locality_cap = 12u;
        }
        if (locality_cap != 0 && heap.n_log > locality_cap) {
            log_info("mlog single-thread replay locality n_log adjust: "
                     "requested=%" PRIu32 " adjusted=%" PRIu32 " heap=%zu",
                     requested_n_log, locality_cap, heap.heap_size);
            heap.n_log = locality_cap;
        }
    }
    mlog_options->mlog_number.val.vuint = heap.n_log;
    heap.mlogs = cc_calloc(heap.n_log, sizeof(struct mlog));
    if (heap.mlogs == NULL) {
        log_crit("failed to allocate mlog headers: %s", strerror(errno));
        exit(EX_CONFIG);
    }

    log_capacity_bytes = cc_calloc(heap.n_log, sizeof(size_t));
    if (log_capacity_bytes == NULL) {
        log_crit("failed to allocate log capacity array: %s", strerror(errno));
        exit(EX_CONFIG);
    }


    heap.backup_mlog = cc_calloc(1, sizeof(struct mlog));
    if (heap.backup_mlog == NULL) {
        log_crit("failed to allocate backup log header: %s", strerror(errno));
        exit(EX_CONFIG);
    }

    pthread_mutex_init(&heap.mtx, NULL);
    pthread_rwlock_init(&heap_rwlock, NULL);
    pthread_mutex_init(&base_guard_mtx, NULL);
    __atomic_store_n(&heap_rwlock_ready, true, __ATOMIC_RELAXED);

    use_cas = option_bool(&mlog_options->mlog_use_cas);

    size_t init_cap = (size_t)INITIAL_LOG_SIZE;
    if (init_cap == 0) {
        init_cap = (size_t)INITIAL_LOG_SIZE;
    }
    if (mlog_single_front_thread && heap.n_log > 0) {
        /*
         * Replay runs with single front thread are very sensitive to repeated
         * realloc growth; seed a larger per-log arena to reduce expansion churn.
         */
        size_t init_div = (size_t)LOG_INIT_CAP_SINGLE_THREAD_DIV;
        if (heap.heap_size >= (size_t)(8ULL << 30)) {
            init_div = 2u;
        } else if (heap.heap_size >= (size_t)(4ULL << 30)) {
            init_div = 3u;
        }
        size_t per_log = heap.heap_size /
            ((size_t)heap.n_log * init_div);
        size_t min_cap = (heap.heap_size >= (size_t)(32ULL << 30)) ?
            (size_t)LOG_INIT_CAP_SINGLE_THREAD_LARGE_HEAP_MIN :
            (size_t)LOG_INIT_CAP_SINGLE_THREAD_MIN;
        size_t max_cap = (size_t)LOG_INIT_CAP_SINGLE_THREAD_MAX;
        size_t cap_limit = _log_gc_safe_cap_limit();
        if (max_cap > cap_limit) {
            max_cap = cap_limit;
        }
        if (per_log < min_cap) {
            per_log = min_cap;
        }
        if (per_log > max_cap) {
            per_log = max_cap;
        }
        if (per_log > init_cap) {
            init_cap = align_to_8byte(per_log);
        }
    }
    proc_time_i now = time_proc_sec();
    size_t prefault_cap = _prefault_cap_for_single_front();

    for (uint32_t i = 0; i < heap.n_log; i++) {
        struct mlog *log = &heap.mlogs[i];

        log->mlog_id = i;
        log->write_offset = 0;
        log->live_bytes = 0;
        log->n_live_items = 0;
        log->total_bytes = 0;
        log->n_total_items = 0;
        log->w_refcount = 0;
        log->r_refcount = 0;
        log->create_at = now;
        log->garbage_collection_at = 0;
        log->last_emergency_gc_at = 0;
        log->last_no_benefit_gc_at = 0;
        log->last_expansion_at[0] = now;
        log->last_expansion_at[1] = now;
        log->gc_cursor = 0;
        log->gc_stop_offset = 0;
        log->gc_moved_items = 0;
        log->gc_deleted_items = 0;
        log->accessible = 1;
        log->evictable = 0;
        log->gc_in_progress = 0;
        log->gc_relocating = 0;
        log->base_relocating = 0;

        pthread_rwlock_init(&log->rwlock, NULL);

        if (heap_used_bytes + init_cap > heap.heap_size) {
            log_crit("insufficient heap for initial log allocation");
            exit(EX_CONFIG);
        }
        uint8_t *init_base = cc_alloc(init_cap);
        __atomic_store_n(&log->base, init_base, __ATOMIC_RELEASE);
        if (init_base == NULL) {
            log_crit("failed to allocate log %" PRIu32 " base: %s", i, strerror(errno));
            exit(EX_CONFIG);
        }
        _prefault_log_prefix(init_base, init_cap, prefault_cap);

        log_capacity_bytes[i] = init_cap;
        heap_used_bytes += init_cap;
    }

    heap.backup_mlog->mlog_id = heap.n_log;
    heap.backup_mlog->write_offset = 0;
    heap.backup_mlog->live_bytes = 0;
    heap.backup_mlog->n_live_items = 0;
    heap.backup_mlog->total_bytes = 0;
    heap.backup_mlog->n_total_items = 0;
    heap.backup_mlog->w_refcount = 0;
    heap.backup_mlog->r_refcount = 0;
    heap.backup_mlog->create_at = now;
    heap.backup_mlog->garbage_collection_at = 0;
    heap.backup_mlog->last_emergency_gc_at = 0;
    heap.backup_mlog->last_no_benefit_gc_at = 0;
    heap.backup_mlog->last_expansion_at[0] = now;
    heap.backup_mlog->last_expansion_at[1] = now;
    heap.backup_mlog->gc_cursor = 0;
    heap.backup_mlog->gc_stop_offset = 0;
    heap.backup_mlog->gc_moved_items = 0;
    heap.backup_mlog->gc_deleted_items = 0;
    heap.backup_mlog->accessible = 0;
    heap.backup_mlog->evictable = 0;
    heap.backup_mlog->gc_in_progress = 0;
    heap.backup_mlog->gc_relocating = 0;
    heap.backup_mlog->base_relocating = 0;
    pthread_rwlock_init(&heap.backup_mlog->rwlock, NULL);

    size_t backup_init_cap = init_cap;
    /*
     * Reserve a modest backup arena up front so GC can still relocate hot logs
     * when heap headroom is tight. This reduces dead-space lock-in under
     * largemem/smallmem profiles.
     */
    size_t backup_floor = 8 * MiB;
    size_t backup_ceiling = 64 * MiB;
    size_t backup_target = heap.heap_size / 64; /* ~1.56% of heap */
    if (backup_target < backup_floor) {
        backup_target = backup_floor;
    }
    if (backup_target > backup_ceiling) {
        backup_target = backup_ceiling;
    }
    if (backup_target > backup_init_cap) {
        backup_init_cap = backup_target;
    }
    if (backup_init_cap > heap.heap_size / 8) {
        backup_init_cap = heap.heap_size / 8;
    }
    size_t hard_cap = _log_cap_hard_limit();
    if (backup_init_cap > hard_cap) {
        backup_init_cap = hard_cap;
    }
    if (backup_init_cap < init_cap) {
        backup_init_cap = init_cap;
    }

    if (heap_used_bytes + backup_init_cap > heap.heap_size) {
        log_crit("insufficient heap for backup log allocation");
        exit(EX_CONFIG);
    }
    uint8_t *backup_init = cc_alloc(backup_init_cap);
    __atomic_store_n(&heap.backup_mlog->base, backup_init, __ATOMIC_RELEASE);
    if (backup_init == NULL) {
        log_crit("failed to allocate backup log base: %s", strerror(errno));
        exit(EX_CONFIG);
    }
    _prefault_log_prefix(backup_init, backup_init_cap, prefault_cap);
    heap_used_bytes += backup_init_cap;
    backup_capacity_bytes = backup_init_cap;
    backup_capacity_floor_bytes = backup_init_cap;

    hashtable_setup((uint32_t)option_uint(&mlog_options->hash_power));
    EHR_setup();
    learnedindex_setup();
    __atomic_store_n(&mlog_fast_reader_guard, 0, __ATOMIC_RELAXED);
#if MLOG_FAST_READER_GUARD
    mlog_fast_reader_guard_runtime_enabled =
        mlog_single_front_thread &&
        hashtable_lock_free_mode() &&
        !mlog_effective_no_gc_fast();
#else
    mlog_fast_reader_guard_runtime_enabled = false;
#endif
    stop = false;
    start_background_thread(NULL);

    mlog_initialized = true;

    log_info("mlog initialized: logs=%" PRIu32 ", heap=%zu, used=%zu",
        heap.n_log, heap.heap_size, heap_used_bytes);
}

void
mlog_teardown(void)
{
    if (!mlog_initialized) {
        log_warn("%s has never been set up", MLOG_MODULE_NAME);
        return;
    }

    stop = true;
    background_teardown();
    hashtable_teardown();
    learnedindex_teardown();

    for (uint32_t i = 0; i < heap.n_log; i++) {
        pthread_rwlock_destroy(&heap.mlogs[i].rwlock);
        uint8_t *base_i = __atomic_load_n(&heap.mlogs[i].base, __ATOMIC_ACQUIRE);
        if (base_i != NULL) {
            cc_free(base_i);
            __atomic_store_n(&heap.mlogs[i].base, NULL, __ATOMIC_RELEASE);
        }
    }

    if (heap.backup_mlog != NULL) {
        pthread_rwlock_destroy(&heap.backup_mlog->rwlock);
        uint8_t *backup_base_ptr =
            __atomic_load_n(&heap.backup_mlog->base, __ATOMIC_ACQUIRE);
        if (backup_base_ptr != NULL) {
            cc_free(backup_base_ptr);
            __atomic_store_n(&heap.backup_mlog->base, NULL, __ATOMIC_RELEASE);
        }
        cc_free(heap.backup_mlog);
    }

    if (log_capacity_bytes != NULL) {
        cc_free(log_capacity_bytes);
        log_capacity_bytes = NULL;
    }

    if (heap.mlogs != NULL) {
        cc_free(heap.mlogs);
    }

    pthread_mutex_destroy(&heap.mtx);
    __atomic_store_n(&heap_rwlock_ready, false, __ATOMIC_RELAXED);
    pthread_mutex_destroy(&base_guard_mtx);
    pthread_rwlock_destroy(&heap_rwlock);

    heap_used_bytes = 0;
    backup_capacity_bytes = 0;
    backup_capacity_floor_bytes = 0;
    __atomic_store_n(&mlog_fast_reader_guard, 0, __ATOMIC_RELAXED);
    mlog_fast_reader_guard_runtime_enabled = false;
    mlog_options = NULL;
    mlog_metrics = NULL;
    mlog_perttl_metrics = NULL;
    mlog_single_front_thread = false;
    mlog_initialized = false;
}

void
mlog_heap_rdlock(void)
{
    pthread_rwlock_rdlock(&heap_rwlock);
    heap_rdlock_depth++;
}

void
mlog_heap_rdunlock(void)
{
    ASSERT(heap_rdlock_depth > 0);
    heap_rdlock_depth--;
    pthread_rwlock_unlock(&heap_rwlock);
}

bool
mlog_heap_tryrdlock(void)
{
    if (pthread_rwlock_tryrdlock(&heap_rwlock) != 0) {
        return false;
    }
    heap_rdlock_depth++;
    return true;
}

bool
mlog_heap_rdlock_is_held(void)
{
    return heap_rdlock_depth > 0;
}

void
mlog_base_guard_lock(void)
{
    pthread_mutex_lock(&base_guard_mtx);
}

void
mlog_base_guard_unlock(void)
{
    pthread_mutex_unlock(&base_guard_mtx);
}

void
mlog_heap_wrlock(void)
{
    pthread_rwlock_wrlock(&heap_rwlock);
}

void
mlog_heap_wrunlock(void)
{
    pthread_rwlock_unlock(&heap_rwlock);
}

size_t
mlog_log_capacity(uint32_t log_id)
{
    if (log_id >= heap.n_log || log_capacity_bytes == NULL) {
        return 0;
    }
    return log_capacity_bytes[log_id];
}

const size_t *
mlog_log_capacity_array(void)
{
    return log_capacity_bytes;
}

uint8_t *
mlog_backup_base(void)
{
    if (heap.backup_mlog == NULL) {
        return NULL;
    }
    return heap.backup_mlog->base;
}

size_t
mlog_backup_capacity(void)
{
    return backup_capacity_bytes;
}

bool
mlog_gc_backup_can_fit(uint32_t log_id)
{
    bool fit = false;

    if (log_id >= heap.n_log || log_capacity_bytes == NULL || heap.mlogs == NULL) {
        return false;
    }

    if (!__atomic_load_n(&heap_rwlock_ready, __ATOMIC_RELAXED)) {
        return mlog_gc_backup_can_fit_quick(log_id);
    }

    pthread_rwlock_rdlock(&heap_rwlock);
    uint32_t stop_offset =
        __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    size_t cap = log_capacity_bytes[log_id];
    size_t need = _gc_backup_need_estimate(log_id, stop_offset, cap);
    if (need == 0) {
        fit = true;
        goto done;
    }

    size_t max_backup = (heap.heap_size > cap) ? (heap.heap_size - cap) : 0;
    size_t hard_cap = _log_cap_hard_limit();
    if (max_backup > hard_cap) {
        max_backup = hard_cap;
    }
    if (need > max_backup) {
        fit = false;
        goto done;
    }

    size_t backup_cap_raw =
        __atomic_load_n(&backup_capacity_bytes, __ATOMIC_RELAXED);
    size_t backup_cap = backup_cap_raw;
    if (backup_cap > max_backup) {
        backup_cap = max_backup;
    }
    if (need <= backup_cap) {
        fit = true;
        goto done;
    }

    size_t used = __atomic_load_n(&heap_used_bytes, __ATOMIC_RELAXED);
    size_t free_heap = (used < heap.heap_size) ? (heap.heap_size - used) : 0;
    size_t need_from_heap = need - backup_cap;
    if (need_from_heap <= free_heap) {
        fit = true;
        goto done;
    }

    size_t reclaimable = 0;
    for (uint32_t i = 0; i < heap.n_log; i++) {
        if (i == log_id) {
            continue;
        }
        struct mlog *cand = &heap.mlogs[i];
        if (cand->accessible == 0 ||
            __atomic_load_n(&cand->gc_in_progress, __ATOMIC_RELAXED) != 0) {
            continue;
        }
        size_t cap_i = log_capacity_bytes[i];
        if (cap_i <= (size_t)INITIAL_LOG_SIZE) {
            continue;
        }
        uint32_t woff =
            __atomic_load_n(&cand->write_offset, __ATOMIC_RELAXED);
        size_t target_i = align_to_8byte((size_t)woff + (64 * KiB));
        if (target_i < (size_t)INITIAL_LOG_SIZE) {
            target_i = (size_t)INITIAL_LOG_SIZE;
        }
        if (target_i >= cap_i) {
            continue;
        }
        size_t add = cap_i - target_i;
        if (reclaimable > SIZE_MAX - add) {
            reclaimable = SIZE_MAX;
            break;
        }
        reclaimable += add;
    }

    size_t total_avail = free_heap;
    if (total_avail < SIZE_MAX - reclaimable) {
        total_avail += reclaimable;
    } else {
        total_avail = SIZE_MAX;
    }
    fit = (need_from_heap <= total_avail);

done:
    pthread_rwlock_unlock(&heap_rwlock);
    return fit;
}

bool
mlog_gc_backup_can_fit_quick(uint32_t log_id)
{
    if (log_id >= heap.n_log || log_capacity_bytes == NULL || heap.mlogs == NULL) {
        return false;
    }

    uint32_t n_log = heap.n_log;
    uint32_t stop_offset =
        __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    uint32_t live_u32 =
        __atomic_load_n(&heap.mlogs[log_id].live_bytes, __ATOMIC_RELAXED);
    size_t cap = log_capacity_bytes[log_id];
    size_t backup_cap_raw =
        __atomic_load_n(&backup_capacity_bytes, __ATOMIC_RELAXED);
    size_t backup_cap = backup_cap_raw;
    size_t used = __atomic_load_n(&heap_used_bytes, __ATOMIC_RELAXED);

    struct gc_backup_fit_cache_entry *cache =
        &g_gc_backup_fit_cache[log_id & (GC_BACKUP_FIT_CACHE_SLOTS - 1u)];
    if (cache->valid &&
        cache->log_id == log_id &&
        cache->stop_offset == stop_offset &&
        cache->live_bytes == live_u32 &&
        cache->n_log == n_log &&
        cache->cap == cap &&
        cache->backup_cap == backup_cap_raw &&
        cache->used_bytes == used) {
        return (cache->fit != 0);
    }

    bool fit = false;
    size_t need = _gc_backup_need_estimate_from_live(stop_offset, cap, live_u32);
    if (need == 0) {
        fit = true;
        goto done;
    }

    size_t max_backup = (heap.heap_size > cap) ? (heap.heap_size - cap) : 0;
    size_t hard_cap = _log_cap_hard_limit();
    if (max_backup > hard_cap) {
        max_backup = hard_cap;
    }
    if (need > max_backup) {
        fit = false;
        goto done;
    }

    if (backup_cap > max_backup) {
        backup_cap = max_backup;
    }
    if (need <= backup_cap) {
        fit = true;
        goto done;
    }

    size_t free_heap = (used < heap.heap_size) ? (heap.heap_size - used) : 0;
    size_t need_from_heap = need - backup_cap;
    fit = (need_from_heap <= free_heap);

done:
    cache->log_id = log_id;
    cache->stop_offset = stop_offset;
    cache->live_bytes = live_u32;
    cache->n_log = n_log;
    cache->cap = cap;
    cache->backup_cap = backup_cap_raw;
    cache->used_bytes = used;
    cache->fit = fit ? 1u : 0u;
    cache->valid = 1u;
    return fit;
}

bool
mlog_heap_can_expand(size_t need_sz)
{
    size_t used = __atomic_load_n(&heap_used_bytes, __ATOMIC_RELAXED);
    if (used >= heap.heap_size) {
        return false;
    }
    if (need_sz == 0) {
        return true;
    }
    return need_sz <= (heap.heap_size - used);
}

bool
log_expansion(uint32_t log_id)
{
    if (log_id >= heap.n_log || log_capacity_bytes == NULL) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return false;
    }
    proc_time_i now = time_proc_sec();
    if (!mlog_heap_can_expand((size_t)LOG_EXPANSION_MIN_DELTA)) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&log->rwlock) != 0) {
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (_mlog_log_has_active_refs(log)) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (now - log->last_expansion_at[1] < LOG_EXPANSION_MIN_INTERVAL) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    size_t cap = log_capacity_bytes[log_id];
    size_t cap_limit = _log_gc_safe_cap_limit();
    if (cap >= cap_limit) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    if (heap_used_bytes >= heap.heap_size) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    size_t free_bytes = heap.heap_size - heap_used_bytes;
    size_t delta = (size_t)((double)cap * (LOG_EXPANSION_RATE - 1.0));
    if (delta == 0 && cap > 0) {
        delta = cap;
    }
    if (free_bytes < delta) {
        delta = free_bytes;
    }
    if (delta < (size_t)LOG_EXPANSION_MIN_DELTA) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    size_t target = cap + delta;
    if (target > cap_limit) {
        target = cap_limit;
    }
    if (target <= cap) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    delta = target - cap;
    if (delta < (size_t)LOG_EXPANSION_MIN_DELTA) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    __atomic_store_n(&log->base_relocating, 1, __ATOMIC_RELEASE);
    if (_mlog_log_has_active_refs(log)) {
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    uint8_t *old_base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    mlog_base_guard_lock();
    uint8_t *tmp = cc_realloc(old_base, target);
    if (tmp == NULL) {
        mlog_base_guard_unlock();
        log_error("log %" PRIu32 " expansion failed", log_id);
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    __atomic_store_n(&log->base, tmp, __ATOMIC_RELEASE);
    mlog_base_guard_unlock();
    log_capacity_bytes[log_id] = target;
    heap_used_bytes += delta;
    _prefault_log_prefix(tmp + cap, delta, _prefault_cap_for_expand_single_front());
    log->last_expansion_at[0] = log->last_expansion_at[1];
    log->last_expansion_at[1] = now;
    __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

bool
log_expand_by_size(uint32_t log_id, size_t need_sz)
{
    if (log_id >= heap.n_log || log_capacity_bytes == NULL || need_sz == 0) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return false;
    }
    proc_time_i now = time_proc_sec();
    if (!mlog_heap_can_expand(need_sz)) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return false;
    }

    if (pthread_rwlock_trywrlock(&log->rwlock) != 0) {
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (_mlog_log_has_active_refs(log)) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (heap_used_bytes >= heap.heap_size) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    size_t free_bytes = heap.heap_size - heap_used_bytes;
    if (free_bytes < need_sz) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    size_t cap = log_capacity_bytes[log_id];
    size_t cap_limit = _log_gc_safe_cap_limit();
    if (cap >= cap_limit) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    size_t grow = need_sz;
    size_t amortized = cap >> LOG_EXPAND_BY_SIZE_AMORTIZE_SHIFT; /* 25% */
    size_t min_grow = (size_t)LOG_EXPAND_BY_SIZE_MIN_GROW;
    if (mlog_single_front_thread) {
        if (heap.heap_size >= LOG_EXPAND_BY_SIZE_XXL_HEAP_MIN &&
            min_grow < (size_t)(128ULL * MiB)) {
            min_grow = (size_t)(128ULL * MiB);
        } else if (heap.heap_size >= LOG_EXPAND_BY_SIZE_LARGE_HEAP_MIN &&
                   min_grow < (size_t)(64ULL * MiB)) {
            min_grow = (size_t)(64ULL * MiB);
        }
    }
    if (amortized < min_grow) {
        amortized = min_grow;
    }
    size_t max_grow = _log_expand_by_size_max_grow();
    if (amortized > max_grow) {
        amortized = max_grow;
    }
    if (grow < amortized) {
        grow = amortized;
    }
    if (grow > free_bytes) {
        grow = free_bytes;
    }

    size_t target = cap + grow;
    if (target > cap_limit) {
        target = cap_limit;
    }
    if (target <= cap) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    grow = target - cap;
    __atomic_store_n(&log->base_relocating, 1, __ATOMIC_RELEASE);
    if (_mlog_log_has_active_refs(log)) {
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    uint8_t *old_base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    mlog_base_guard_lock();
    uint8_t *tmp = cc_realloc(old_base, target);
    if (tmp == NULL) {
        mlog_base_guard_unlock();
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    __atomic_store_n(&log->base, tmp, __ATOMIC_RELEASE);
    mlog_base_guard_unlock();
    log_capacity_bytes[log_id] = target;
    heap_used_bytes += grow;
    _prefault_log_prefix(tmp + cap, grow, _prefault_cap_for_expand_single_front());
    log->last_expansion_at[0] = log->last_expansion_at[1];
    log->last_expansion_at[1] = now;
    __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

bool
log_shrinkage(uint32_t log_id)
{
    /*
     * Runtime shrink is only enabled on the single-front-thread trace-replay
     * path. In multi-thread mode keep it disabled until the concurrent lookup
     * races are better characterized.
     */
    if (!mlog_single_front_thread) {
        return false;
    }
    if (heap.heap_size >= LOG_SINGLE_THREAD_LARGE_HEAP_MIN) {
        return false;
    }

    if (log_id >= heap.n_log || log_capacity_bytes == NULL) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return false;
    }
    pthread_rwlock_wrlock(&log->rwlock);
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (_mlog_log_has_active_refs(log)) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    proc_time_i now = time_proc_sec();
    if (now - log->last_expansion_at[1] < LOG_SHRINKAGE_MIN_INTERVAL) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    size_t cap = log_capacity_bytes[log_id];

    if (cap <= (size_t)INITIAL_LOG_SIZE) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    size_t target = (size_t)(cap * (1.0 - LOG_SHRINKAGE_RATE));
    size_t min_cap = (size_t)INITIAL_LOG_SIZE;
    if (min_cap < (size_t)LOG_SHRINKAGE_MIN_CAP) {
        min_cap = (size_t)LOG_SHRINKAGE_MIN_CAP;
    }
    if (target < min_cap) {
        target = min_cap;
    }

    size_t reserve_cap =
        align_to_8byte((size_t)log->write_offset + (size_t)LOG_SHRINKAGE_MIN_HEADROOM);
    if (reserve_cap > target) {
        target = reserve_cap;
    }

    if (target < (size_t)log->write_offset) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    if (target >= cap) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    size_t delta = cap - target;
    __atomic_store_n(&log->base_relocating, 1, __ATOMIC_RELEASE);
    if (_mlog_log_has_active_refs(log)) {
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    uint8_t *old_base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    mlog_base_guard_lock();
    uint8_t *tmp = cc_realloc(old_base, target);
    if (tmp == NULL) {
        mlog_base_guard_unlock();
        log_error("log %" PRIu32 " shrinkage failed", log_id);
        __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    __atomic_store_n(&log->base, tmp, __ATOMIC_RELEASE);
    mlog_base_guard_unlock();
    log_capacity_bytes[log_id] = target;
    heap_used_bytes -= delta;
    log->last_expansion_at[0] = log->last_expansion_at[1];
    log->last_expansion_at[1] = now;
    __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

bool
log_is_accessible(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    return heap.mlogs[log_id].accessible != 0;
}

struct item*
log_reserve_item_fast(uint32_t log_id, size_t sz)
{
    if (log_id >= heap.n_log || log_capacity_bytes == NULL) {
        return NULL;
    }

    bool single_front_thread = mlog_single_front_thread;
    if (!single_front_thread) {
        return log_reserve_item(log_id, sz);
    }

    struct mlog *log = &heap.mlogs[log_id];
    uint8_t gc_state = __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
    uint8_t relocating = __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED);
    if (gc_state != 0 || relocating != 0) {
        return NULL;
    }

    _mlog_rref_inc(log);

    gc_state = __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
    relocating = __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED);
    if (gc_state != 0 || relocating != 0) {
        _mlog_rref_dec(log);
        return NULL;
    }

    size_t cap = __atomic_load_n(&log_capacity_bytes[log_id], __ATOMIC_RELAXED);
    uint32_t offset = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    size_t offset_limit = (size_t)UINT32_MAX;
    if (offset_limit > (size_t)MLOG_LOG_CAP_GUARD_BYTES) {
        offset_limit -= (size_t)MLOG_LOG_CAP_GUARD_BYTES;
    }
    size_t eff_cap = cap;
    if (eff_cap > offset_limit) {
        eff_cap = offset_limit;
    }
    if ((size_t)offset + sz > eff_cap) {
        _mlog_rref_dec(log);
        return NULL;
    }

    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    if (base == NULL) {
        _mlog_rref_dec(log);
        return NULL;
    }

    __atomic_store_n(&log->write_offset, offset + (uint32_t)sz,
                     __ATOMIC_RELAXED);
    return (struct item *)(base + offset);
}

struct item*
log_reserve_item(uint32_t log_id, size_t sz)
{
    if (log_id >= heap.n_log || log_capacity_bytes == NULL) {
        log_warn("invalid log_id %" PRIu32, log_id);
        _mlog_diag_note_alloc_fail(ALLOC_FAIL_INVALID, log_id);
        return NULL;
    }

    struct mlog *log = &heap.mlogs[log_id];
    bool single_front_thread = mlog_single_front_thread;

    if (single_front_thread) {
        uint8_t gc_state = __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
        uint8_t relocating = __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED);
        if (gc_state != 0 || relocating != 0) {
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_GC_BUSY, log_id);
            return NULL;
        }

        _mlog_rref_inc(log);

        gc_state = __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
        relocating = __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED);
        if (gc_state != 0 || relocating != 0) {
            _mlog_rref_dec(log);
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_GC_BUSY, log_id);
            return NULL;
        }

        size_t cap = __atomic_load_n(&log_capacity_bytes[log_id], __ATOMIC_RELAXED);
        uint32_t offset = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);

        size_t offset_limit = (size_t)UINT32_MAX;
        if (offset_limit > (size_t)MLOG_LOG_CAP_GUARD_BYTES) {
            offset_limit -= (size_t)MLOG_LOG_CAP_GUARD_BYTES;
        }
        size_t eff_cap = cap;
        if (eff_cap > offset_limit) {
            eff_cap = offset_limit;
        }

        if ((size_t)offset + sz <= eff_cap) {
            uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
            if (base != NULL) {
                __atomic_store_n(&log->write_offset, offset + (uint32_t)sz,
                                 __ATOMIC_RELAXED);
                return (struct item *)(base + offset);
            }
            _mlog_rref_dec(log);
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_LOCK_BUSY, log_id);
            return NULL;
        }

        _mlog_rref_dec(log);
        uint64_t emit =
            __atomic_add_fetch(&alloc_no_space_log_emit, 1, __ATOMIC_RELAXED);
        if ((emit & ((1u << 16) - 1u)) == 1u) {
            log_warn("not enough space in log %" PRIu32
                     " for size %zu (suppressed=%" PRIu64 ")",
                     log_id, sz, emit - 1);
        }
        _mlog_diag_note_alloc_fail(ALLOC_FAIL_NO_SPACE, log_id);
        _mlog_diag_note_alloc_no_space_detail(sz, eff_cap, offset);
        return NULL;
    }

    while (true) {
        uint8_t gc_state = __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
        if (gc_state != 0) {
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_GC_BUSY, log_id);
            return NULL;
        }
        pthread_rwlock_rdlock(&log->rwlock);
        gc_state = __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED);
        if (gc_state != 0) {
            pthread_rwlock_unlock(&log->rwlock);
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_GC_BUSY, log_id);
            return NULL;
        }
        size_t cap = log_capacity_bytes[log_id];
        uint32_t offset = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);

        size_t offset_limit = (size_t)UINT32_MAX;
        if (offset_limit > (size_t)MLOG_LOG_CAP_GUARD_BYTES) {
            offset_limit -= (size_t)MLOG_LOG_CAP_GUARD_BYTES;
        }
        size_t eff_cap = cap;
        if (eff_cap > offset_limit) {
            eff_cap = offset_limit;
        }

        if ((size_t)offset + sz <= eff_cap) {
            if (__atomic_compare_exchange_n(&log->write_offset, &offset,
                    offset + (uint32_t)sz, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                _mlog_rref_inc(log);
                pthread_rwlock_unlock(&log->rwlock);
                return (struct item *)(log->base + offset);
            }
            pthread_rwlock_unlock(&log->rwlock);
            continue;
        }

        pthread_rwlock_unlock(&log->rwlock);

        pthread_rwlock_wrlock(&log->rwlock);
        if (_mlog_log_has_active_refs(log)) {
            pthread_rwlock_unlock(&log->rwlock);
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_LOCK_BUSY, log_id);
            return NULL;
        }
        cap = log_capacity_bytes[log_id];
        offset_limit = (size_t)UINT32_MAX;
        if (offset_limit > (size_t)MLOG_LOG_CAP_GUARD_BYTES) {
            offset_limit -= (size_t)MLOG_LOG_CAP_GUARD_BYTES;
        }
        eff_cap = cap;
        if (eff_cap > offset_limit) {
            eff_cap = offset_limit;
        }
        offset = log->write_offset;
        if ((size_t)offset + sz > eff_cap) {
            pthread_rwlock_unlock(&log->rwlock);
            uint64_t emit =
                __atomic_add_fetch(&alloc_no_space_log_emit, 1, __ATOMIC_RELAXED);
            if ((emit & ((1u << 16) - 1u)) == 1u) {
                log_warn("not enough space in log %" PRIu32
                         " for size %zu (suppressed=%" PRIu64 ")",
                         log_id, sz, emit - 1);
            }
            _mlog_diag_note_alloc_fail(ALLOC_FAIL_NO_SPACE, log_id);
            _mlog_diag_note_alloc_no_space_detail(sz, eff_cap, offset);
            return NULL;
        }

        log->write_offset = offset + (uint32_t)sz;
        _mlog_rref_inc(log);
        pthread_rwlock_unlock(&log->rwlock);
        return (struct item *)(log->base + offset);
    }
}

struct mlog*
get_log_data_start(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        log_warn("invalid log_id %" PRIu32, log_id);
        return NULL;
    }

    return (struct mlog *)heap.mlogs[log_id].base;
}

int32_t
log_id_from_item(const struct item *it)
{
    if (it == NULL || log_capacity_bytes == NULL) {
        return -1;
    }

    const uint8_t *ptr = (const uint8_t *)it;
    for (uint32_t i = 0; i < heap.n_log; i++) {
        const uint8_t *base = heap.mlogs[i].base;
        size_t cap = log_capacity_bytes[i];
        if (base != NULL && ptr >= base && ptr < base + cap) {
            return (int32_t)i;
        }
    }

    return -1;
}

bool
erase_all_item_on_log(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    pthread_rwlock_wrlock(&heap_rwlock);
    pthread_rwlock_wrlock(&log->rwlock);
    if (!_wait_refcnt_zero(log, log_id)) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    uint32_t offset = 0;
    while (offset < log->write_offset) {
        struct item *it = (struct item *)(log->base + offset);
        size_t it_sz = _item_alloc_size(it);
        if (it_sz == 0 || offset + it_sz > log->write_offset) {
            break;
        }

        struct bstring key = {.data = item_key(it), .len = it->klen};
        hashtable_delete(&key);
        it->deleted = 1;
        offset += (uint32_t)it_sz;
    }

    log->write_offset = 0;
    log->live_bytes = 0;
    log->n_live_items = 0;
    log->total_bytes = 0;
    log->n_total_items = 0;

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

bool
erase_all_item_on_log_try(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&log->rwlock) != 0) {
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }
    if (_mlog_log_has_active_refs(log)) {
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    uint32_t offset = 0;
    while (offset < log->write_offset) {
        struct item *it = (struct item *)(log->base + offset);
        size_t it_sz = _item_alloc_size(it);
        if (it_sz == 0 || offset + it_sz > log->write_offset) {
            break;
        }

        struct bstring key = {.data = item_key(it), .len = it->klen};
        hashtable_delete(&key);
        it->deleted = 1;
        offset += (uint32_t)it_sz;
    }

    log->write_offset = 0;
    log->live_bytes = 0;
    log->n_live_items = 0;
    log->total_bytes = 0;
    log->n_total_items = 0;

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

bool
erase_all_item_on_log_quick(uint32_t log_id, uint32_t wait_us)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&log->rwlock) != 0) {
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    bool single_front_thread = mlog_single_front_thread;
    bool allow_timeout_wipe =
        single_front_thread &&
        heap.heap_size >= (size_t)(2ULL << 30);
    proc_time_fine_i start_us = _mono_us();
    while (_mlog_log_has_active_refs(log)) {
        if (single_front_thread && wait_us <= 300u) {
            pthread_rwlock_unlock(&log->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return false;
        }
        if ((_mono_us() - start_us) >= (proc_time_fine_i)wait_us) {
            if (!allow_timeout_wipe) {
                pthread_rwlock_unlock(&log->rwlock);
                pthread_rwlock_unlock(&heap_rwlock);
                return false;
            }
            break;
        }
        usleep(50);
    }

    /*
     * Fast emergency wipe: reset log metadata in O(1). Hashtable stale entries
     * are filtered by write_offset bounds and reclaimed lazily on future probes.
     */
    log->write_offset = 0;
    log->live_bytes = 0;
    log->n_live_items = 0;
    log->total_bytes = 0;
    log->n_total_items = 0;

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

bool
compact_all_item_on_log_quick(uint32_t log_id, uint32_t wait_us)
{
    return compact_item_on_log_for_insert_quick(log_id, 0, wait_us, false);
}

bool
compact_item_on_log_for_insert_quick(uint32_t log_id, size_t need_sz,
                                     uint32_t wait_us, bool allow_ttl_evict)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (pthread_rwlock_trywrlock(&heap_rwlock) != 0) {
        return false;
    }
    if (pthread_rwlock_trywrlock(&log->rwlock) != 0) {
        pthread_rwlock_unlock(&heap_rwlock);
        return false;
    }

    proc_time_fine_i start_us = _mono_us();
    while (_mlog_log_has_active_refs(log)) {
        if (mlog_single_front_thread && wait_us <= 300u) {
            pthread_rwlock_unlock(&log->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return false;
        }
        if ((_mono_us() - start_us) >= (proc_time_fine_i)wait_us) {
            pthread_rwlock_unlock(&log->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return false;
        }
        usleep(50);
    }

    uint32_t old_write_offset = log->write_offset;
    if (old_write_offset == 0) {
        log->live_bytes = 0;
        log->n_live_items = 0;
        log->total_bytes = 0;
        log->n_total_items = 0;
        pthread_rwlock_unlock(&log->rwlock);
        pthread_rwlock_unlock(&heap_rwlock);
        return true;
    }

    proc_time_i now = time_proc_sec();
    proc_time_i ttl_evict_cutoff = now;
    if (allow_ttl_evict) {
        uint32_t ttl_window = SELECTIVE_COMPACT_TTL_WINDOW_LARGE_SEC;
        if (heap.heap_size <= (size_t)(1ULL * GiB)) {
            ttl_window = SELECTIVE_COMPACT_TTL_WINDOW_TINY_SEC;
        } else if (heap.heap_size <= (size_t)(2ULL * GiB)) {
            ttl_window = SELECTIVE_COMPACT_TTL_WINDOW_SMALL_SEC;
        } else if (heap.heap_size <= (size_t)(8ULL * GiB)) {
            ttl_window = SELECTIVE_COMPACT_TTL_WINDOW_MEDIUM_SEC;
        } else if (heap.heap_size >= SELECTIVE_COMPACT_TTL_WINDOW_XLARGE_HEAP_MIN &&
                   ttl_window > SELECTIVE_COMPACT_TTL_WINDOW_LARGE_CAP_SEC) {
            ttl_window = SELECTIVE_COMPACT_TTL_WINDOW_LARGE_CAP_SEC;
        }
        if (heap.heap_size >= SELECTIVE_COMPACT_TTL_WINDOW_XXLARGE_HEAP_MIN &&
            need_sz > 0) {
            size_t cap_hint = mlog_log_capacity(log_id);
            uint32_t woff_hint =
                __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
            uint32_t live_hint =
                __atomic_load_n(&log->live_bytes, __ATOMIC_RELAXED);
            size_t used_hint = ((size_t)woff_hint > cap_hint) ? cap_hint
                                                               : (size_t)woff_hint;
            size_t live_hint_sz = ((size_t)live_hint > used_hint) ? used_hint
                                                                   : (size_t)live_hint;
            size_t remaining_hint = cap_hint - used_hint;
            size_t dead_hint = used_hint - live_hint_sz;
            if (remaining_hint + dead_hint < need_sz &&
                ttl_window < SELECTIVE_COMPACT_TTL_WINDOW_XLARGE_CAP_SEC) {
                ttl_window = SELECTIVE_COMPACT_TTL_WINDOW_XLARGE_CAP_SEC;
            }
        }
        if ((proc_time_i)ttl_window <= (proc_time_i)(INT32_MAX - now)) {
            ttl_evict_cutoff = now + (proc_time_i)ttl_window;
        } else {
            ttl_evict_cutoff = (proc_time_i)INT32_MAX;
        }
    }
    uint32_t src_offset = 0;
    uint32_t scan_stop = old_write_offset;
    uint32_t dst_offset = 0;
    uint32_t live_bytes = 0;
    uint32_t compacted_items = 0;
    struct selective_compact_candidate *candidates =
        g_selective_compact_candidates;
    struct selective_compact_candidate *selected =
        g_selective_compact_selected;
    size_t n_candidates = 0;
    size_t n_selected = 0;

    while (src_offset < old_write_offset) {
        if (src_offset + ITEM_HDR_SIZE > old_write_offset) {
            scan_stop = src_offset;
            break;
        }

        struct item *src_it = (struct item *)(log->base + src_offset);
        size_t it_sz = _item_alloc_size(src_it);
        if (it_sz < ITEM_HDR_SIZE || src_it->klen == 0 ||
            src_offset + it_sz > old_write_offset) {
            scan_stop = src_offset;
            break;
        }

        uint32_t exp_time = src_it->expiration_time;
        bool is_live = (!src_it->deleted && !item_is_expired(src_it, now));
        if (is_live) {
            live_bytes += (uint32_t)it_sz;
            if (allow_ttl_evict && exp_time != 0) {
                bool near_window = ((proc_time_i)exp_time <= ttl_evict_cutoff);
                if (near_window) {
                    uint64_t hv = _mlog_item_key_hash64(src_it);
                    if (hashtable_pressure_hot_recent_hash(hv)) {
                        src_offset += (uint32_t)it_sz;
                        continue;
                    }
                    struct selective_compact_candidate cand = {
                        .offset = src_offset,
                        .it_sz = (uint32_t)it_sz,
                        .exp_time = exp_time,
                        .near_window = true,
                    };
                    _selective_compact_candidate_push(candidates,
                                                      &n_candidates, &cand);
                }
            }
        }
        src_offset += (uint32_t)it_sz;
    }

    if ((size_t)live_bytes + need_sz > mlog_log_capacity(log_id)) {
        if (!allow_ttl_evict || n_candidates == 0) {
            pthread_rwlock_unlock(&log->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return false;
        }

        qsort(candidates, n_candidates, sizeof(candidates[0]),
              _selective_compact_candidate_cmp);
        size_t need_drop = (size_t)live_bytes + need_sz - mlog_log_capacity(log_id);
        size_t dropped = 0;
        for (size_t i = 0; i < n_candidates && dropped < need_drop; i++) {
            selected[n_selected++] = candidates[i];
            dropped += (size_t)candidates[i].it_sz;
        }
        if (dropped < need_drop) {
            pthread_rwlock_unlock(&log->rwlock);
            pthread_rwlock_unlock(&heap_rwlock);
            return false;
        }
        qsort(selected, n_selected, sizeof(selected[0]), _selective_compact_offset_cmp);
    }

    src_offset = 0;
    size_t selected_idx = 0;
    while (src_offset < scan_stop) {
        if (src_offset + ITEM_HDR_SIZE > scan_stop) {
            break;
        }

        struct item *src_it = (struct item *)(log->base + src_offset);
        size_t it_sz = _item_alloc_size(src_it);
        if (it_sz < ITEM_HDR_SIZE || src_it->klen == 0 ||
            src_offset + it_sz > scan_stop) {
            break;
        }

        uint32_t exp_time = src_it->expiration_time;
        bool li_tracked = item_li_tracked(src_it);
        bool is_live = (!src_it->deleted && !item_is_expired(src_it, now));
        bool drop_live =
            is_live &&
            selected_idx < n_selected &&
            selected[selected_idx].offset == src_offset;
        if (!is_live || drop_live) {
            uint64_t hv = _mlog_item_key_hash64(src_it);
            hashtable_evict_prehashed((const char *)item_key(src_it), src_it->klen,
                                      (uint64_t)log_id, (uint64_t)src_offset, hv);
            learnedindex_record_delete(log_id, src_offset, exp_time,
                                       li_tracked);
            if (drop_live) {
                selected_idx++;
            }
            src_offset += (uint32_t)it_sz;
            continue;
        }

        uint32_t new_offset = dst_offset;
        if (new_offset != src_offset) {
            memmove(log->base + new_offset, src_it, it_sz);
        }
        struct item *new_it = (struct item *)(log->base + new_offset);
        new_it->log_id = log_id;

        bool relinked = hashtable_relink_or_insert_it(
            (const char *)item_key(new_it), new_it->klen, (uint64_t)log_id,
            (uint64_t)src_offset, (uint64_t)log_id, (uint64_t)new_offset);
        if (relinked) {
            if (new_offset != src_offset) {
                learnedindex_record_move(log_id, src_offset, new_offset,
                                         new_it->expiration_time, li_tracked);
            }
            dst_offset += (uint32_t)it_sz;
            compacted_items += 1;
        } else {
            learnedindex_record_delete(log_id, src_offset, exp_time,
                                       li_tracked);
        }

        src_offset += (uint32_t)it_sz;
    }

    log->write_offset = dst_offset;
    log->live_bytes = dst_offset;
    log->n_live_items = compacted_items;
    log->total_bytes = dst_offset;
    log->n_total_items = compacted_items;

    pthread_rwlock_unlock(&log->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);
    return true;
}

void
garbage_collection(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return;
    }

    pthread_mutex_lock(&heap.mtx);
    if (__atomic_load_n(&heap.mlog_in_GC, __ATOMIC_RELAXED) != UINT32_MAX) {
        pthread_mutex_unlock(&heap.mtx);
        return;
    }
    __atomic_store_n(&heap.mlog_in_GC, log_id, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&heap.mtx);

    struct mlog *log = &heap.mlogs[log_id];
    struct mlog *backup = heap.backup_mlog;
    bool new_round =
        __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0;

    if (new_round) {
        log->gc_cursor = 0;
        log->gc_stop_offset = 0;
        log->gc_moved_items = 0;
        log->gc_deleted_items = 0;
        pthread_rwlock_wrlock(&backup->rwlock);
        backup->write_offset = 0;
        backup->live_bytes = 0;
        backup->n_live_items = 0;
        backup->total_bytes = 0;
        backup->n_total_items = 0;
        backup->r_refcount = 0;
        backup->w_refcount = 0;
        pthread_rwlock_unlock(&backup->rwlock);
        log_info("mlog gc begin log=%" PRIu32 " write_offset=%" PRIu32 " cap=%zu",
                 log_id, log->write_offset,
                 log_capacity_bytes != NULL ? log_capacity_bytes[log_id] : 0);
    }

    pthread_rwlock_wrlock(&log->rwlock);
    __atomic_store_n(&log->gc_in_progress, 1, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&log->rwlock);

    proc_time_fine_i wait_start_us = _mono_us();
    while (_mlog_log_has_active_refs(log)) {
        if ((_mono_us() - wait_start_us) >=
            (proc_time_fine_i)LOG_GC_WAIT_REF_TIMEOUT * 1000000LL) {
            log_warn("mlog gc wait refcount timeout log=%u w_refcount=%u r_refcount=%u fg_guard=%u",
                     log_id,
                     __atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED),
                     __atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED),
                     mlog_fast_reader_guard_count());
            log->garbage_collection_at = time_proc_sec();
            __atomic_store_n(&log->gc_in_progress, 0, __ATOMIC_RELAXED);
            if (log->gc_cursor == 0 && log->gc_moved_items == 0 &&
                log->gc_deleted_items == 0) {
                __atomic_store_n(&log->gc_relocating, 0, __ATOMIC_RELAXED);
            }
            pthread_mutex_lock(&heap.mtx);
            __atomic_store_n(&heap.mlog_in_GC, UINT32_MAX, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&heap.mtx);
            _mlog_diag_emit_if_due(time_proc_sec());
            return;
        }
        usleep(50);
    }

    size_t cap = log_capacity_bytes != NULL ? log_capacity_bytes[log_id] : 0;
    uint32_t stop_offset = log->write_offset;
    size_t gc_need = _gc_backup_need_estimate(log_id, stop_offset, cap);
    backup_ensure_result_e ensure_res = _ensure_backup_capacity_gc(log_id, gc_need);
    if (ensure_res != BACKUP_ENSURE_OK) {
        const char *ensure_reason = _backup_ensure_reason_str(ensure_res);
        log_warn("mlog gc abort log=%" PRIu32
                 " reason=backup_capacity_%s need=%zu cap=%zu write_offset=%" PRIu32,
                 log_id, ensure_reason, gc_need, cap, stop_offset);
        switch (ensure_res) {
        case BACKUP_ENSURE_FAIL_CAP_LIMIT:
            break;
        case BACKUP_ENSURE_FAIL_REF_BUSY:
            break;
        case BACKUP_ENSURE_FAIL_HEAP:
            break;
        case BACKUP_ENSURE_FAIL_ALLOC:
            break;
        default:
            break;
        }
        proc_time_i now = time_proc_sec();
        bool heap_retry =
            (ensure_res == BACKUP_ENSURE_FAIL_HEAP &&
             cap <= (128 * MiB));
        bool retry_soon = (ensure_res == BACKUP_ENSURE_FAIL_REF_BUSY ||
                           ensure_res == BACKUP_ENSURE_FAIL_ALLOC ||
                           heap_retry);
        if (retry_soon) {
            /*
             * Ref-busy/alloc-transient aborts are not "no-benefit" GC and
             * should be retried quickly to avoid foreground emergency reclaim.
             */
            log->garbage_collection_at = heap_retry ? (now + LOG_GC_MIN_INTERVAL) : now;
        } else {
            log->garbage_collection_at = now + LOG_GC_ABORT_BACKOFF;
            __atomic_store_n(&log->last_no_benefit_gc_at, now, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&log->gc_in_progress, 0, __ATOMIC_RELAXED);
        if (log->gc_cursor == 0 && log->gc_moved_items == 0 &&
            log->gc_deleted_items == 0) {
            __atomic_store_n(&log->gc_relocating, 0, __ATOMIC_RELAXED);
        }
        pthread_mutex_lock(&heap.mtx);
        __atomic_store_n(&heap.mlog_in_GC, UINT32_MAX, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&heap.mtx);
        if (retry_soon) {
            mlog_schedule_gc(log_id);
        }
        _mlog_diag_emit_if_due(time_proc_sec());
        return;
    }

    if (new_round) {
        __atomic_store_n(&log->gc_relocating, 1, __ATOMIC_RELAXED);
    }

    uint32_t offset = log->gc_cursor;
    if (offset > stop_offset) {
        offset = stop_offset;
    }
    uint8_t *backup_base = backup->base;
    uint32_t backup_write_offset = backup->write_offset;
    uint32_t backup_live_bytes = backup->live_bytes;
    uint32_t backup_live_items = backup->n_live_items;
    uint32_t backup_total_bytes = backup->total_bytes;
    uint32_t backup_total_items = backup->n_total_items;
    uint64_t total_moved_bytes = 0;
    while (true) {
        proc_time_i now = time_proc_sec();
        proc_time_fine_i slice_started_us = _mono_us();
        uint32_t moved = 0;
        uint32_t deleted = 0;
        uint32_t scanned = 0;
        uint64_t moved_bytes = 0;
        uint64_t deleted_bytes = 0;
        uint32_t slice_item_limit = LOG_GC_SLICE_MAX_ITEMS;
        uint32_t slice_time_limit_ms = LOG_GC_SLICE_MAX_MS;
        if (mlog_single_front_thread) {
            if (slice_item_limit > LOG_GC_SLICE_MAX_ITEMS_SINGLE_FRONT) {
                slice_item_limit = LOG_GC_SLICE_MAX_ITEMS_SINGLE_FRONT;
            }
            if (slice_time_limit_ms > LOG_GC_SLICE_MAX_MS_SINGLE_FRONT) {
                slice_time_limit_ms = LOG_GC_SLICE_MAX_MS_SINGLE_FRONT;
            }
        }
        size_t remaining = (stop_offset >= cap) ? 0 : (cap - stop_offset);
        bool near_full = (cap > 0 && remaining <= (cap / 16));
        if (slice_item_limit > 0 && cap > 0) {
            if (remaining <= (cap / 8)) {
                if (slice_item_limit <= (UINT32_MAX / 4u)) {
                    slice_item_limit *= 4u;
                } else {
                    slice_item_limit = UINT32_MAX;
                }
            } else if (remaining <= (cap / 4)) {
                if (slice_item_limit <= (UINT32_MAX / 2u)) {
                    slice_item_limit *= 2u;
                } else {
                    slice_item_limit = UINT32_MAX;
                }
            }
        }
        {
            uint32_t fg_refs = (uint32_t)__atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED) +
                               (uint32_t)__atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED);
            uint32_t fg_guard = mlog_fast_reader_guard_count();
            if (fg_refs <= UINT32_MAX - fg_guard) {
                fg_refs += fg_guard;
            } else {
                fg_refs = UINT32_MAX;
            }
            if (fg_refs >= 8) {
                uint32_t item_cap = near_full ? 4096u : 1024u;
                uint32_t time_cap = near_full ? 30u : 10u;
                if (slice_item_limit == 0 || slice_item_limit > item_cap) {
                    slice_item_limit = item_cap;
                }
                if (slice_time_limit_ms == 0 || slice_time_limit_ms > time_cap) {
                    slice_time_limit_ms = time_cap;
                }
            } else if (fg_refs >= 4) {
                uint32_t item_cap = near_full ? 6144u : 2048u;
                uint32_t time_cap = near_full ? 40u : 20u;
                if (slice_item_limit == 0 || slice_item_limit > item_cap) {
                    slice_item_limit = item_cap;
                }
                if (slice_time_limit_ms == 0 || slice_time_limit_ms > time_cap) {
                    slice_time_limit_ms = time_cap;
                }
            } else if (fg_refs >= 2) {
                uint32_t item_cap = near_full ? 8192u : 4096u;
                uint32_t time_cap = near_full ? 60u : 35u;
                if (slice_item_limit == 0 || slice_item_limit > item_cap) {
                    slice_item_limit = item_cap;
                }
                if (slice_time_limit_ms == 0 || slice_time_limit_ms > time_cap) {
                    slice_time_limit_ms = time_cap;
                }
            }
        }

        while (offset < stop_offset) {
        if (offset + ITEM_HDR_SIZE > stop_offset) {
            offset = stop_offset;
            break;
        }
        struct item *it = (struct item *)(log->base + offset);
        size_t it_sz = _item_alloc_size(it);
        if (it_sz < ITEM_HDR_SIZE || it->klen == 0 ||
            offset + it_sz > stop_offset) {
            log_warn("mlog gc stop on invalid item log=%" PRIu32 " off=%" PRIu32,
                     log_id, offset);
            offset = stop_offset;
            break;
        }

        if (!it->deleted && !item_is_expired(it, now)) {
            uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
            if (base == NULL) {
                break;
            }
            uint8_t *kptr = (uint8_t *)item_key(it);
            if (it->klen == 0 ||
                kptr < base ||
                kptr + it->klen > base + stop_offset) {
                log_warn("mlog gc stop on corrupted key range log=%" PRIu32
                         " off=%" PRIu32, log_id, offset);
                offset = stop_offset;
                break;
            }

            if (backup_base == NULL ||
                (size_t)backup_write_offset + it_sz > backup_capacity_bytes) {
                log_warn("mlog gc stop log=%" PRIu32
                         " reason=backup_overflow off=%" PRIu32
                         " need=%zu backup_write=%" PRIu32 " backup_cap=%zu",
                         log_id, offset, it_sz, backup_write_offset,
                         backup_capacity_bytes);
                break;
            }
            uint32_t new_off = backup_write_offset;
            struct item *new_it = (struct item *)(backup_base + new_off);
            backup_write_offset += (uint32_t)it_sz;
            cc_memcpy(new_it, it, it_sz);

            bool relinked = hashtable_relink_or_insert_it(
                item_key(it), it->klen, log_id, offset, log_id, new_off);
            if (relinked) {
                learnedindex_record_move(log_id, offset, new_off,
                                         it->expiration_time,
                                         item_li_tracked(it));
                backup_live_bytes += (uint32_t)it_sz;
                backup_live_items += 1;
                backup_total_bytes += (uint32_t)it_sz;
                backup_total_items += 1;
                moved += 1;
                moved_bytes += (uint64_t)it_sz;
            } else {
                learnedindex_record_delete(log_id, offset, it->expiration_time,
                                           item_li_tracked(it));
            }
        } else {
            struct bstring key = {.data = item_key(it), .len = it->klen};
            hashtable_evict((const char *)key.data, key.len, log_id, offset);
            learnedindex_record_delete(log_id, offset, it->expiration_time,
                                       item_li_tracked(it));
            deleted += 1;
            deleted_bytes += (uint64_t)it_sz;
        }

        scanned++;
        offset += (uint32_t)it_sz;

        if (slice_item_limit > 0 && scanned >= slice_item_limit) {
            break;
        }
        if (slice_time_limit_ms > 0 &&
            (_mono_us() - slice_started_us) >=
                ((proc_time_fine_i)slice_time_limit_ms * 1000)) {
            break;
        }
        }

        backup->write_offset = backup_write_offset;
        backup->live_bytes = backup_live_bytes;
        backup->n_live_items = backup_live_items;
        backup->total_bytes = backup_total_bytes;
        backup->n_total_items = backup_total_items;

        log->gc_cursor = offset;
        log->gc_stop_offset = stop_offset;
        log->gc_moved_items += moved;
        log->gc_deleted_items += deleted;
        total_moved_bytes += moved_bytes;


        if (offset < stop_offset) {
            log->garbage_collection_at = time_proc_sec();
            __atomic_store_n(&log->gc_in_progress, 0, __ATOMIC_RELAXED);
            pthread_mutex_lock(&heap.mtx);
            __atomic_store_n(&heap.mlog_in_GC, UINT32_MAX, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&heap.mtx);
            mlog_schedule_gc(log_id);
            _mlog_diag_emit_if_due(time_proc_sec());
            return;
        }
        break;
    }

    /*
     * Block new lock-free readers from pinning this log while we prepare the
     * final base swap, then wait for in-flight readers to drain.
     */
    __atomic_store_n(&log->base_relocating, 1, __ATOMIC_RELEASE);

    /*
     * item_get now releases heap rdlock immediately after grabbing w_refcount.
     * Before swapping bases, wait for in-flight readers on this log to drain.
     */
    proc_time_fine_i wait_w_start_us = _mono_us();
    while (_mlog_log_has_active_refs(log)) {
        if ((_mono_us() - wait_w_start_us) >=
            (proc_time_fine_i)LOG_GC_WAIT_REF_TIMEOUT * 1000000LL) {
            log_warn("mlog gc wait w_ref timeout log=%u w_refcount=%u r_refcount=%u fg_guard=%u",
                     log_id,
                     __atomic_load_n(&log->w_refcount, __ATOMIC_RELAXED),
                     __atomic_load_n(&log->r_refcount, __ATOMIC_RELAXED),
                     mlog_fast_reader_guard_count());
            log->garbage_collection_at = time_proc_sec();
            __atomic_store_n(&log->gc_in_progress, 0, __ATOMIC_RELAXED);
            pthread_mutex_lock(&heap.mtx);
            __atomic_store_n(&heap.mlog_in_GC, UINT32_MAX, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&heap.mtx);
            mlog_schedule_gc(log_id);
            __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
            _mlog_diag_emit_if_due(time_proc_sec());
            return;
        }
        usleep(50);
    }

    pthread_rwlock_wrlock(&heap_rwlock);
    pthread_rwlock_wrlock(&backup->rwlock);

    size_t old_log_cap = log_capacity_bytes != NULL ? log_capacity_bytes[log_id] : 0;
    size_t old_backup_cap = backup_capacity_bytes;

    uint8_t *tmp_base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    uint8_t *backup_base_cur = __atomic_load_n(&backup->base, __ATOMIC_ACQUIRE);
    mlog_base_guard_lock();
    __atomic_store_n(&log->base, backup_base_cur, __ATOMIC_RELEASE);
    __atomic_store_n(&backup->base, tmp_base, __ATOMIC_RELEASE);
    mlog_base_guard_unlock();

    if (log_capacity_bytes != NULL) {
        log_capacity_bytes[log_id] = old_backup_cap;
    }
    backup_capacity_bytes = old_log_cap;

    log->write_offset = backup->write_offset;
    log->live_bytes = backup->live_bytes;
    log->n_live_items = backup->n_live_items;
    log->total_bytes = backup->total_bytes;
    log->n_total_items = backup->n_total_items;
    log->garbage_collection_at = time_proc_sec();

    uint32_t total_moved = log->gc_moved_items;
    uint32_t total_deleted = log->gc_deleted_items;
    log_info("mlog gc log=%" PRIu32 " moved=%" PRIu32 " deleted=%" PRIu32
             " write_offset=%" PRIu32 " cap=%zu",
             log_id, total_moved, total_deleted, log->write_offset,
             log_capacity_bytes != NULL ? log_capacity_bytes[log_id] : 0);

    if (stop_offset > 0) {
        uint32_t reclaimed = stop_offset > log->write_offset ?
            (stop_offset - log->write_offset) : 0;
        __atomic_add_fetch(&g_mlog_gc_total_runs, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_mlog_gc_total_moved_items, total_moved,
                           __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_mlog_gc_total_deleted_items, total_deleted,
                           __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_mlog_gc_total_moved_bytes, total_moved_bytes,
                           __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_mlog_gc_total_reclaimed_bytes, reclaimed,
                           __ATOMIC_RELAXED);
        if (reclaimed < (stop_offset >> 10)) { /* < 0.10% */
            __atomic_store_n(&log->last_no_benefit_gc_at, time_proc_sec(),
                             __ATOMIC_RELAXED);
        }
    }

    mlog_report_gc_result(log_id, total_moved, total_deleted);
    mlog_gc_done(log_id);

    backup->write_offset = 0;
    backup->live_bytes = 0;
    backup->n_live_items = 0;
    backup->total_bytes = 0;
    backup->n_total_items = 0;
    backup->r_refcount = 0;
    backup->w_refcount = 0;

    pthread_rwlock_unlock(&backup->rwlock);
    pthread_rwlock_unlock(&heap_rwlock);

    log->gc_cursor = 0;
    log->gc_stop_offset = 0;
    log->gc_moved_items = 0;
    log->gc_deleted_items = 0;
    __atomic_store_n(&log->base_relocating, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&log->gc_in_progress, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&log->gc_relocating, 0, __ATOMIC_RELAXED);

    pthread_mutex_lock(&heap.mtx);
    __atomic_store_n(&heap.mlog_in_GC, UINT32_MAX, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&heap.mtx);

    _try_restore_backup_floor_gc(log_id);

    if (log_capacity_bytes != NULL) {
        size_t cap_now = log_capacity_bytes[log_id];
        if (cap_now > (size_t)INITIAL_LOG_SIZE * 2 &&
            log->live_bytes < (cap_now / 4)) {
            (void)log_shrinkage(log_id);
        }
    }
    _mlog_diag_emit_if_due(time_proc_sec());
}
