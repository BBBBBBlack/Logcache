#include "item.h"
#include "hashtable.h"
#include "mlog.h"
#include "learnedindex.h"
#include "ehr.h"
#include "background.h"

#include <cc_debug.h>
#include <cc_mm.h>
#include <stdio.h>
#include <inttypes.h>
#include <time.h>

#define XXH_INLINE_ALL
#include <hash/xxhash.h>

extern struct hash_table *hashtable;
extern struct ring EHR;
extern mlog_metrics_st *mlog_metrics;
extern mlog_perttl_metrics_st *mlog_perttl_metrics;
extern mlog_heapinfo_st heap;
extern mlog_options_st *mlog_options;

proc_time_i   flush_at = -1;

static __thread uint32_t g_li_insert_counter       = 0;
static __thread int32_t g_last_gc_hint_log_id      = -1;
static __thread proc_time_fine_i g_last_gc_hint_at_us = 0;
static __thread proc_time_fine_i g_last_gc_hint_any_us = 0;
static __thread proc_time_fine_i g_last_gc_force_at_us = 0;
static __thread proc_time_fine_i g_last_alloc_fail_gc_req_at_us = 0;
static __thread proc_time_fine_i g_last_alloc_fail_gc_sparse_req_at_us = 0;
static __thread proc_time_fine_i g_last_emergency_reclaim_req_at_us = 0;
static __thread proc_time_fine_i g_last_ttl_pressure_reclaim_try_at_us = 0;
static __thread proc_time_fine_i g_last_ttl_pressure_reclaim_fail_at_us = 0;
static __thread proc_time_fine_i g_last_ttl_postfail_reclaim_at_us = 0;
static __thread proc_time_fine_i g_large_noerase_tail_until_us[64];
static __thread uint32_t g_large_noerase_tail_nlog = 0;
static __thread proc_time_fine_i g_reclaim_avoid_until_us[64];
static __thread uint32_t g_reclaim_avoid_nlog = 0;
static __thread uint32_t g_alloc_fail_streak = 0;
static __thread uint32_t g_primary_fast_fail_pressure = 0;
static __thread uint32_t g_get_expired_cleanup_ctr = 0;
typedef enum {
    RECLAIM_PICK_NONE = 0,
    RECLAIM_PICK_SPARSE = 1,
    RECLAIM_PICK_LIGHT = 2,
    RECLAIM_PICK_OTHER = 3,
} reclaim_pick_reason_e;
static __thread reclaim_pick_reason_e g_last_reclaim_pick_reason =
    RECLAIM_PICK_NONE;
static __thread int8_t g_single_front_cached = -1;
static __thread proc_time_i g_get_cached_now = 0;
static __thread uint32_t g_get_cached_now_ctr = 0;
static __thread proc_time_fine_i g_log_nospace_until_us[64];
static __thread uint32_t g_log_nospace_nlog = 0;
static __thread proc_time_fine_i g_nogc_compact_cooldown_until_us[64];
static __thread uint32_t g_nogc_compact_nlog = 0;
static __thread proc_time_fine_i g_fg_insert_compact_cooldown_until_us[64];
static __thread uint32_t g_fg_insert_compact_nlog = 0;
static __thread proc_time_fine_i g_fg_insert_compact_global_until_us = 0;
static __thread proc_time_fine_i g_ttl_reclaim_compact_cooldown_until_us[64];
static __thread uint32_t g_ttl_reclaim_compact_nlog = 0;
static __thread proc_time_fine_i g_emergency_selective_cooldown_until_us[64];
static __thread uint32_t g_emergency_selective_cooldown_nlog = 0;
static __thread uint32_t g_backup_fit_cache_woff_q[64];
static __thread uint8_t g_backup_fit_cache_canfit[64];
static __thread uint8_t g_backup_fit_cache_valid[64];
static __thread uint32_t g_backup_fit_cache_nlog = 0;
static __thread int32_t g_fallback_log_cache_id = -1;
static __thread proc_time_fine_i g_fallback_log_cache_until_us = 0;
static __thread int32_t g_fallback_log_cache_by_base[64];
static __thread proc_time_fine_i g_fallback_log_cache_until_by_base[64];
static __thread uint32_t g_fallback_log_cache_nlog = 0;
static __thread uint32_t g_fallback_rr_cursor = 0;
static __thread const struct item *g_last_reserved_item = NULL;
static __thread uint64_t g_last_reserved_hv = 0;
static __thread uint8_t g_last_reserved_inplace_update = 0;
static __thread bool g_replay_skip_value_copy = false;
static __thread uint32_t g_fast_guard_hold_cnt = 0;
static __thread uint64_t g_get_hash_cache_key = 0;
static __thread uint64_t g_get_hash_cache_hv = 0;
static __thread uint8_t g_get_hash_cache_valid = 0;
static __thread uint8_t g_item_get_mode_cached = 0;
static __thread const size_t *g_log_capacity_arr_cached = NULL;
static uint64_t g_mt_ttl_reclaim_gate_us = 0;

enum {
    ITEM_GET_MODE_LOCK_FREE_BIT = 1u << 0,
    ITEM_GET_MODE_NO_GC_FAST_BIT = 1u << 1,
    ITEM_GET_MODE_FAST_GUARD_BIT = 1u << 2,
    ITEM_GET_MODE_VALID_BIT = 1u << 7,
};

#ifndef MLOG_DEBUG_OBSERVE
#define MLOG_DEBUG_OBSERVE 0
#endif

#ifndef MLOG_BOTTLENECK_OBSERVE
#define MLOG_BOTTLENECK_OBSERVE 0
#endif

typedef enum {
    ROUTE_SRC_PRIMARY_FAST = 0,
    ROUTE_SRC_ALT_PICK = 1,
    ROUTE_SRC_SMALL_EHR = 2,
    ROUTE_SRC_PREPROBE_RECLAIM = 3,
    ROUTE_SRC_BESTALT = 4,
    ROUTE_SRC_PROBE = 5,
    ROUTE_SRC_PRESSURE_FIRST = 6,
    ROUTE_SRC_ALLOC = 7,
    ROUTE_SRC_ALLOC_EHR_RETRY = 8,
    ROUTE_SRC_POSTFAIL_RECLAIM = 9,
    ROUTE_SRC_PRESSURE_RECLAIM = 10,
    ROUTE_SRC_MAX = 11,
} mlog_route_src_e;

#if MLOG_DEBUG_OBSERVE
static uint64_t g_debug_item_insert_ok = 0;
static uint64_t g_debug_item_insert_fail = 0;
static uint64_t g_debug_item_alloc_fail = 0;
static uint64_t g_debug_ttl_reclaim_calls = 0;
static uint64_t g_debug_ttl_reclaim_force_calls = 0;
static uint64_t g_debug_ttl_reclaimed_bytes = 0;
#define MLOG_DEBUG_INC(_counter)                                           \
    __atomic_add_fetch(&(_counter), 1, __ATOMIC_RELAXED)
#define MLOG_DEBUG_ADD(_counter, _delta)                                   \
    __atomic_add_fetch(&(_counter), (_delta), __ATOMIC_RELAXED)
#else
#define MLOG_DEBUG_INC(_counter) do { (void)0; } while (0)
#define MLOG_DEBUG_ADD(_counter, _delta) do { (void)0; } while (0)
#endif

#if MLOG_BOTTLENECK_OBSERVE
#define MLOG_OBS_ROUTE_MAX_LOGS 64u
static uint64_t g_obs_reserve_calls = 0;
static uint64_t g_obs_route_simple_hash = 0;
static uint64_t g_obs_route_ehr = 0;
static uint64_t g_obs_primary_fast_hit = 0;
static uint64_t g_obs_primary_fast_fail = 0;
static uint64_t g_obs_primary_fail_capacity = 0;
static uint64_t g_obs_primary_fail_gc_or_reloc = 0;
static uint64_t g_obs_primary_fail_other = 0;
static uint64_t g_obs_alt_pick_attempt = 0;
static uint64_t g_obs_alt_pick_hit = 0;
static uint64_t g_obs_probe_steps = 0;
static uint64_t g_obs_probe_hit = 0;
static uint64_t g_obs_probe_rr_path = 0;
static uint64_t g_obs_probe_stride_path = 0;
static uint64_t g_obs_pressure_first_attempt = 0;
static uint64_t g_obs_pressure_first_hit = 0;
static uint64_t g_obs_pressure_preprobe_attempt = 0;
static uint64_t g_obs_pressure_preprobe_hit = 0;
static uint64_t g_obs_ttl_reclaim_attempt = 0;
static uint64_t g_obs_ttl_reclaim_hit = 0;
static uint64_t g_obs_ttl_reclaim_skip_expand = 0;
static uint64_t g_obs_ttl_reclaim_postfail_attempt = 0;
static uint64_t g_obs_ttl_reclaim_postfail_hit = 0;
static uint64_t g_obs_ttl_reclaim_bytes = 0;
static uint64_t g_obs_ttl_reclaim_not_enough = 0;
static uint64_t g_obs_ttl_reclaim_compact_pick_empty = 0;
static uint64_t g_obs_ttl_reclaim_compact_cooldown_skip = 0;
static uint64_t g_obs_ttl_reclaim_compact_attempt = 0;
static uint64_t g_obs_ttl_reclaim_compact_success = 0;
static uint64_t g_obs_ttl_reclaim_compact_reserve_fail = 0;
static uint64_t g_obs_ttl_reclaim_direct_reserve_hit = 0;
static uint64_t g_obs_ttl_reclaim_compact_hit = 0;
static uint64_t g_obs_item_alloc_calls = 0;
static uint64_t g_obs_item_alloc_orig_hit = 0;
static uint64_t g_obs_item_alloc_expand_hit = 0;
static uint64_t g_obs_item_alloc_fg_compact_attempt = 0;
static uint64_t g_obs_item_alloc_fg_compact_hit = 0;
static uint64_t g_obs_item_alloc_fallback_hit = 0;
static uint64_t g_obs_item_alloc_final_fail = 0;
static uint64_t g_obs_insert_ok = 0;
static uint64_t g_obs_insert_fail = 0;
static uint64_t g_obs_emergency_attempt = 0;
static uint64_t g_obs_emergency_compact_attempt = 0;
static uint64_t g_obs_emergency_compact_hit = 0;
static uint64_t g_obs_emergency_selective_attempt = 0;
static uint64_t g_obs_emergency_selective_hit = 0;
static uint64_t g_obs_emergency_erase_attempt = 0;
static uint64_t g_obs_emergency_erase_hit = 0;
static uint64_t g_obs_base_log_hits[MLOG_OBS_ROUTE_MAX_LOGS];
static uint64_t g_obs_final_log_hits[MLOG_OBS_ROUTE_MAX_LOGS];
static uint64_t g_obs_reroute_to_log_hits[MLOG_OBS_ROUTE_MAX_LOGS];
static uint64_t g_obs_route_src_hits[ROUTE_SRC_MAX];
static uint64_t g_obs_route_src_reroute_hits[ROUTE_SRC_MAX];
static uint64_t g_obs_base_log_overflow = 0;
static uint64_t g_obs_final_log_overflow = 0;
static uint64_t g_obs_reroute_to_log_overflow = 0;
#define MLOG_OBS_INC(_counter) __atomic_add_fetch(&(_counter), 1, __ATOMIC_RELAXED)
#define MLOG_OBS_ADD(_counter, _delta) __atomic_add_fetch(&(_counter), (_delta), __ATOMIC_RELAXED)
#else
#define MLOG_OBS_INC(_counter) do { (void)0; } while (0)
#define MLOG_OBS_ADD(_counter, _delta) do { (void)0; } while (0)
#endif
/*
 * Pressure-time doorkeeper admission:
 * for constrained medium heaps, skip one-off keys when allocator is under
 * sustained pressure, and only admit keys seen recently.
 */
#define ADMIT_DK_BITS (1u << 20)           /* 1,048,576 bits => 128 KiB bitmap */
#define ADMIT_DK_WORDS (ADMIT_DK_BITS >> 6)
#define ADMIT_DK_ROTATE_OPS (1u << 20)
#define ADMIT_DK_REJECT_ENABLE 1
#define ADMIT_DK_MAX_HEAP ((size_t)(6ULL << 30))
#define ADMIT_DK_REJECT_MIN_FAIL_STREAK 32u
#define ADMIT_DK_REJECT_MIN_HEAP ((size_t)(8ULL << 30))
#define ADMIT_DK_REJECT_MIN_FAIL_PRESSURE 16u
#define LARGE_SHORTTTL_DK_ENABLE 0
#define LARGE_SHORTTTL_DK_HEAP_MIN ((size_t)(8ULL << 30))
#define LARGE_SHORTTTL_DK_MAX_TTL_SEC 1800u
#define LARGE_SHORTTTL_DK_MIN_FAIL_STREAK 128u
#define LARGE_SHORTTTL_DK_MIN_FAIL_PRESSURE 16u
#define MID_SHORTTTL_HASH_ADMIT_ENABLE 1
#define MID_SHORTTTL_HASH_ADMIT_HEAP_MIN ((size_t)(512ULL << 20))
#define MID_SHORTTTL_HASH_ADMIT_HEAP_MAX ((size_t)(16ULL << 30))
#define MID_SHORTTTL_HASH_ADMIT_MAX_TTL_SEC 120u
#define MID_SHORTTTL_HASH_ADMIT_REJECT_MASK 0x1u
static __thread uint64_t g_admit_dk_cur[ADMIT_DK_WORDS];
static __thread uint64_t g_admit_dk_prev[ADMIT_DK_WORDS];
static __thread uint32_t g_admit_dk_ops = 0;
/*
 * In-place update lookup doorkeeper:
 * avoid paying an extra hash-table get on likely-unique keys.
 */
#define INPLACE_DK_BITS (1u << 20)   /* 1,048,576 bits -> 128 KiB bitmap */
#define INPLACE_DK_WORDS (INPLACE_DK_BITS >> 6)
#define INPLACE_DK_ROTATE_OPS (1u << 17)
#define INPLACE_UPDATE_MAX_HEAP ((size_t)(16ULL << 30))
static __thread uint64_t g_inplace_dk_cur[INPLACE_DK_WORDS];
static __thread uint64_t g_inplace_dk_prev[INPLACE_DK_WORDS];
static __thread uint32_t g_inplace_dk_ops = 0;
static __thread uint64_t g_item_alloc_fail_log_emit = 0;
static __thread uint64_t g_item_reserve_fail_log_emit = 0;


/* Steady-state LI sampling; keep set fast path light. */
#define LI_INSERT_DOWNSAMPLE_SHIFT 5u
/* Under pressure, keep partial signal without blocking set fast-path. */
#define LI_INSERT_PRESSURE_SHIFT 2u
/* Under severe pressure, keep signal but still protect set hot path. */
#define LI_INSERT_SEVERE_SHIFT 1u
/* Disable LI updates while a log still has plenty of headroom. */
#define LI_ACTIVE_REMAINING_RATIO 4u
#define LI_ACTIVE_REMAINING_MIN (8 * MiB)
/* Keep front-GC signal responsive but avoid per-failure enqueue overhead. */
#define GC_HINT_SAME_LOG_MIN_US 80000
#define GC_HINT_ANY_LOG_MIN_US 40000
#define GC_HINT_FORCE_MIN_US 40000
#define GC_FAIL_REQ_MIN_US 120000
#define GC_FAIL_SPARSE_REQ_MIN_US 500000
#define GC_FAIL_SPARSE_REQ_MID_MIN_US 3000000
#define GC_FAIL_SPARSE_REQ_XL_LIVE_PCT 18u
#define GC_FAIL_SPARSE_REQ_MID_LIVE_PCT 6u
#define ALLOC_FAIL_EMERGENCY_STREAK 2048u
#define EMERGENCY_RECLAIM_REQ_MIN_US 20000
#define EMERGENCY_RECLAIM_QUICK_WAIT_US 200u
#define EMERGENCY_RECLAIM_MIN_WRITE (2 * MiB)
#define EMERGENCY_RECLAIM_OVERRIDE_FAIL_STREAK 16384u
#define EMERGENCY_RECLAIM_OVERRIDE_MAX_LIVE_BYTES (64 * MiB)
#define EMERGENCY_RECLAIM_DENSE_LIVE_PCT 88u
#define EMERGENCY_RECLAIM_SMALL_CAP_GUARD (128 * MiB)
#define EMERGENCY_RECLAIM_SMALL_LIVE_GUARD (32 * MiB)
#define EMERGENCY_COMPACT_MIN_WRITE (128 * MiB)
#define EMERGENCY_COMPACT_MIN_RECLAIM (64 * MiB)
#define EMERGENCY_COMPACT_MAX_LIVE_PCT 45u
#define EMERGENCY_LARGE_NOERASE_TAIL_COOLDOWN_US 20000
#define EMERGENCY_LARGE_NOERASE_TAIL_COOLDOWN_SEVERE_US 10000
#define EMERGENCY_LARGE_NOERASE_AVOID_US 50000
#define EMERGENCY_LARGE_NOERASE_AVOID_SEVERE_US 20000
#define EMERGENCY_LARGE_NOERASE_SEVERE_FAIL_STREAK \
    (ALLOC_FAIL_EMERGENCY_STREAK * 2u)
#define ALLOC_FAIL_SPACE_FIRST_STREAK 8u
#define LOG_NO_SPACE_COOLDOWN_US 50000
#define LOG_NO_SPACE_UNRECLAIMABLE_COOLDOWN_US 200000
#define ALLOC_UNRECLAIMABLE_REMAINING_MIN (512 * KiB)
#define ALLOC_UNRECLAIMABLE_REMAINING_RATIO 16
#define FORCE_RECLAIM_MIN_WRITE (64 * KiB)
#define FORCE_RECLAIM_LIGHT_LIVE_MAX (16 * MiB)
#define FORCE_RECLAIM_LIGHT_TINY_CAP_GUARD (96 * MiB)
#define FORCE_RECLAIM_SPARSE_FAIL_STREAK 1024u
#define FORCE_RECLAIM_SPARSE_MIN_CAP ((size_t)1536 * (size_t)MiB)
#define FORCE_RECLAIM_SPARSE_XL_CAP ((size_t)3072 * (size_t)MiB)
#define FORCE_RECLAIM_SPARSE_MIN_WRITE (512 * MiB)
#define FORCE_RECLAIM_SPARSE_LIVE_MAX (960 * MiB)
#define FORCE_RECLAIM_SPARSE_LIVE_PCT 20u
#define FORCE_RECLAIM_SPARSE_XL_LIVE_PCT 28u
#define FORCE_RECLAIM_SPARSE_SMALL_LIVE_MAX (1536 * MiB)
#define FORCE_RECLAIM_SPARSE_SMALL_LIVE_PCT 30u
#define FORCE_RECLAIM_SPARSE_SMALL_XL_LIVE_PCT 40u
#define FALLBACK_LOG_CACHE_US 50000
#define BACKUP_FIT_CACHE_SHIFT 16u
#define LOG_TINY_ALLOC_SKIP_CAP (8 * KiB)
#define LOG_TINY_ALLOC_MIN_REMAINING 256
#define GET_NOW_CACHE_REFRESH_MASK 0x3FFu
#define NOGC_COMPACT_MIN_WRITE (128 * MiB)
#define NOGC_COMPACT_MIN_DEAD_BYTES (96 * MiB)
#define NOGC_COMPACT_WAIT_US 300u
#define NOGC_COMPACT_COOLDOWN_US 5000000
#define NOGC_ERASE_MAX_LIVE_BYTES (32 * MiB)
#define NOGC_COMPACT_MIN_DEAD_PCT 65u
#define ITEM_FAST_RESERVE_CAP_GUARD_BYTES (1 * MiB)
#define LARGE_HEAP_SIMPLE_PLACEMENT_HEAP_MIN ((size_t)(8ULL << 30))
#define SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX ((size_t)(2ULL << 30))
#define MID_HEAP_SIMPLE_PLACEMENT_HEAP_MIN ((size_t)(2ULL << 30))
#define MID_HEAP_SIMPLE_PLACEMENT_HEAP_MAX ((size_t)(8ULL << 30))
#define MID_HEAP_TTL_EHR_PLACEMENT_HEAP_MIN ((size_t)(6ULL << 30))
#define MID_HEAP_SIMPLE_PLACEMENT_FAIL_STREAK_MAX 256u
#define SMALL_HEAP_SIMPLE_PLACEMENT_FAIL_STREAK_MAX 128u
#define SMALL_HEAP_EHR_REROUTE_FAIL_STREAK 24u
#define SMALL_HEAP_BESTALT_FAIL_STREAK 64u
#define LARGE_HEAP_EHR_ROUTE_MIN_FAIL_STREAK 512u
#define LARGE_EHR_SUBSET_FAIL_PRESSURE_KB4 64u
#define LARGE_EHR_SUBSET_FAIL_PRESSURE_KB8 256u
#define NO_TTL_2CHOICE_HEAP_MIN ((size_t)(4ULL << 30))
#define NO_TTL_2CHOICE_MIN_FAIL_PRESSURE 32u
#define EHR_MULTI_CHOICE_MIN_FAIL_PRESSURE 1024u
#define FALLBACK_PREF_MIN_FAIL_PRESSURE 32u
#define EXPANDABLE_PRESELECT_MIN_FAIL_PRESSURE 8u
#define PRIMARY_FAST_FAIL_PRESSURE_INC 3u
#define PRIMARY_FAST_FAIL_PRESSURE_DEC 1u
#define SMALL_HEAP_RR_PROBE_BUDGET_LOW 2u
#define SMALL_HEAP_RR_PROBE_BUDGET_MID 4u
#define SMALL_HEAP_RR_PROBE_BUDGET_HIGH 6u
#define TTL_PRESSURE_RECLAIM_MIN_FAIL_STREAK 64u
#define TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MIN ((size_t)(4ULL << 30))
#define TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MAX ((size_t)(5ULL << 30))
#define TTL_PRESSURE_RECLAIM_MEDIUM_TARGET_MIN_BYTES (2 * MiB)
#define TTL_PRESSURE_RECLAIM_MEDIUM_MIN_FAIL_STREAK 40u
#define TTL_PRESSURE_RECLAIM_LARGE_HEAP_MIN_FAIL_STREAK 40u
#define TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX ((size_t)(384ULL << 20))
#define TTL_PRESSURE_RECLAIM_TINY_MIN_FAIL_STREAK 16u
#define TTL_PRESSURE_RECLAIM_MIN_US 100000
#define TTL_PRESSURE_RECLAIM_MEDIUM_MIN_US 120000
#define TTL_PRESSURE_RECLAIM_TINY_MIN_US 70000
#define TTL_PRESSURE_RECLAIM_FAIL_COOLDOWN_US 120000
#define TTL_PRESSURE_FORCE_RECLAIM_MIN_FAIL_STREAK 256u
#define TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MIN_FAIL_STREAK 192u
#define TTL_PRESSURE_FORCE_RECLAIM_MIN_HEAP ((size_t)(256ULL << 20))
#define TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX ((size_t)(5ULL << 30))
#define TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX ((size_t)(1ULL << 30))
#define TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK 64u
#define TTL_PRESSURE_FORCE_RECLAIM_MIN_BYTES_SMALL (768 * KiB)
#define TTL_PRESSURE_FORCE_RECLAIM_MIN_BYTES_TINY (384 * KiB)
#define TTL_PRESSURE_FORCE_RECLAIM_MIN_BYTES_LARGE (2 * MiB)
#define TTL_PRESSURE_FORCE_RECLAIM_MAX_BYTES (8 * MiB)
#define TTL_POSTFAIL_RECLAIM_MIN_US 120000
#define TTL_PRESSURE_MT_MIN_FAIL_STREAK 1u
#define TTL_PRESSURE_MT_GATE_MIN_US 120000u
#define ADMIT_DK_PRESSURE_STREAK 16u
#define EHR_ROTATE_MIN_FAIL_STREAK 512u
#define EHR_ALT_PICK_MIN_FAIL_STREAK 256u
#define SELECTIVE_COMPACT_MIN_FAIL_STREAK 128u
#define SELECTIVE_COMPACT_MAX_HEAP ((size_t)(16ULL * GiB))
#define SELECTIVE_COMPACT_EXT_HEAP_MIN ((size_t)(14ULL * GiB))
#define SELECTIVE_COMPACT_EMERGENCY_MIN_FAIL_STREAK 1536u
#define TTL_RECLAIM_COMPACT_COOLDOWN_US 100000LL
#define FG_INSERT_COMPACT_MIN_FAIL_STREAK 96u
#define FG_INSERT_COMPACT_TINY_MIN_FAIL_STREAK 32u
#define FG_INSERT_COMPACT_SMALL_MIN_FAIL_STREAK 256u
#define FG_INSERT_COMPACT_LARGE_MIN_FAIL_STREAK 128u
#define FG_INSERT_COMPACT_COOLDOWN_US 500000LL
#define FG_INSERT_COMPACT_WAIT_US 150u

#if MLOG_BOTTLENECK_OBSERVE
#define TTL_PRESSURE_RECLAIM_LARGE_HEAP_MIN_FAIL_STREAK_EFF 24u
#else
#define TTL_PRESSURE_RECLAIM_LARGE_HEAP_MIN_FAIL_STREAK_EFF \
    TTL_PRESSURE_RECLAIM_LARGE_HEAP_MIN_FAIL_STREAK
#endif

#ifndef MLOG_HOTPATH_METRICS
#define MLOG_HOTPATH_METRICS 0
#endif

#if MLOG_HOTPATH_METRICS
#define MLOG_HOT_INCR(_metric) INCR(mlog_metrics, _metric)
#else
#define MLOG_HOT_INCR(_metric) do { (void)0; } while (0)
#endif

#ifndef MLOG_ALLOC_METRICS
#define MLOG_ALLOC_METRICS 0
#endif

#if MLOG_ALLOC_METRICS
#define MLOG_ALLOC_INCR(_metric) INCR(mlog_metrics, _metric)
#else
#define MLOG_ALLOC_INCR(_metric) do { (void)0; } while (0)
#endif

#ifndef MLOG_FORCE_GET_REF_PIN
#define MLOG_FORCE_GET_REF_PIN 0
#endif

static inline proc_time_fine_i
_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (proc_time_fine_i)ts.tv_sec * 1000000LL +
           (proc_time_fine_i)(ts.tv_nsec / 1000);
}

static inline proc_time_fine_i
_mono_us_coarse(void)
{
    /*
     * Failure-path routing/cooldown checks do not need per-call clock_gettime.
     * Refresh every 64 calls to cut vdso overhead under sustained pressure.
     */
    static __thread proc_time_fine_i cached_now_us = 0;
    static __thread uint32_t cached_now_ctr = 0;
    if ((cached_now_ctr++ & 0xFFu) == 0u) {
        cached_now_us = _mono_us();
    }
    return cached_now_us;
}

static inline proc_time_i
_item_get_now_cached(void)
{
    if ((g_get_cached_now_ctr++ & GET_NOW_CACHE_REFRESH_MASK) == 0u) {
        g_get_cached_now = time_proc_sec();
    }
    return g_get_cached_now;
}

static inline bool
_item_get_do_expired_cleanup(void)
{
    if (heap.heap_size < (size_t)(6ULL << 30)) {
        return true;
    }

    /*
     * Steady state: cleanup sampling reduces get-path overhead. 6-8GiB heaps
     * can still be read-heavy; switch back to eager cleanup only under severe
     * allocation pressure so live-byte accounting catches up for GC.
     */
    uint32_t fail_streak = g_alloc_fail_streak;
    if (heap.heap_size < (size_t)(8ULL << 30)) {
        if (fail_streak >= 32u) {
            return true;
        }
        return (((++g_get_expired_cleanup_ctr) & 0x1u) == 0u);
    }

    if (fail_streak >= 32u) {
        return true;
    }

    uint32_t mask = (fail_streak < 8u) ? 0xFFu : 0x3Fu;
    return (((++g_get_expired_cleanup_ctr) & mask) == 0u);
}

static inline uint8_t
_item_get_mode(void)
{
    uint8_t mode = g_item_get_mode_cached;
    if (__builtin_expect((mode & ITEM_GET_MODE_VALID_BIT) == 0u, 0)) {
        bool lf = hashtable_lock_free_mode();
        mode = ITEM_GET_MODE_VALID_BIT;
        if (lf) {
            mode |= ITEM_GET_MODE_LOCK_FREE_BIT;
        }
        if (lf && mlog_effective_no_gc_fast()) {
            mode |= ITEM_GET_MODE_NO_GC_FAST_BIT;
        }
        if (!MLOG_FORCE_GET_REF_PIN &&
            mlog_fast_reader_guard_enabled()) {
            mode |= ITEM_GET_MODE_FAST_GUARD_BIT;
        }
        g_item_get_mode_cached = mode;
    }
    return mode;
}

static inline void
_item_get_mode_snapshot(bool *lock_free, bool *no_gc_fast,
                        bool *fast_guard_allowed)
{
    uint8_t mode = _item_get_mode();
    *lock_free = (mode & ITEM_GET_MODE_LOCK_FREE_BIT) != 0u;
    *no_gc_fast = (mode & ITEM_GET_MODE_NO_GC_FAST_BIT) != 0u;
    *fast_guard_allowed = (mode & ITEM_GET_MODE_FAST_GUARD_BIT) != 0u;
}

#if MLOG_BOTTLENECK_OBSERVE
static inline void
_obs_record_log_hit(uint64_t *arr, uint64_t *overflow, uint32_t log_id)
{
    if (log_id < MLOG_OBS_ROUTE_MAX_LOGS) {
        __atomic_add_fetch(&arr[log_id], 1, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(overflow, 1, __ATOMIC_RELAXED);
    }
}

static inline void
_obs_record_base_route(int32_t log_id)
{
    if (log_id >= 0) {
        _obs_record_log_hit(g_obs_base_log_hits, &g_obs_base_log_overflow,
                            (uint32_t)log_id);
    }
}

static inline void
_obs_record_final_route(uint32_t base_log_id, uint32_t final_log_id,
                        mlog_route_src_e src)
{
    _obs_record_log_hit(g_obs_final_log_hits, &g_obs_final_log_overflow,
                        final_log_id);
    if ((uint32_t)src < ROUTE_SRC_MAX) {
        __atomic_add_fetch(&g_obs_route_src_hits[src], 1, __ATOMIC_RELAXED);
    }
    if (base_log_id != UINT32_MAX && base_log_id != final_log_id) {
        _obs_record_log_hit(g_obs_reroute_to_log_hits,
                            &g_obs_reroute_to_log_overflow, final_log_id);
        if ((uint32_t)src < ROUTE_SRC_MAX) {
            __atomic_add_fetch(&g_obs_route_src_reroute_hits[src], 1,
                               __ATOMIC_RELAXED);
        }
    }
}
#else
static inline void
_obs_record_base_route(int32_t log_id)
{
    (void)log_id;
}

static inline void
_obs_record_final_route(uint32_t base_log_id, uint32_t final_log_id,
                        int src)
{
    (void)base_log_id;
    (void)final_log_id;
    (void)src;
}
#endif

static inline bool
_log_tiny_low_remaining(uint32_t log_id, size_t need_sz);

static inline bool
_log_unreclaimable_low_space(uint32_t log_id, size_t need_sz);

static inline bool
_log_fast_reserve_eligible(uint32_t log_id, size_t need_sz);

static inline size_t
_log_fast_remaining_bytes(uint32_t log_id);

static inline size_t
_log_capacity_fast(uint32_t log_id);

static inline struct item *
_try_log_reserve_item(uint32_t log_id, size_t sz, bool single_front_thread);

static inline bool
_single_front_thread_mode(void);

static inline uint32_t
_front_n_thread(void)
{
    if (mlog_options == NULL) {
        return 1u;
    }
    uint32_t n_thread = option_uint(&mlog_options->n_thread);
    return (n_thread == 0u) ? 1u : n_thread;
}

static inline uint32_t
_mt_reclaim_fail_streak_floor(void)
{
    uint32_t n_thread = _front_n_thread();
    if (n_thread >= 8u) {
        return (heap.heap_size <= (size_t)(8ULL << 30)) ? 16u : 8u;
    }
    if (n_thread >= 4u) {
        return (heap.heap_size <= (size_t)(2ULL << 30)) ? 12u : 6u;
    }
    return TTL_PRESSURE_MT_MIN_FAIL_STREAK;
}

static inline proc_time_fine_i
_mt_reclaim_interval_floor(proc_time_fine_i interval_us)
{
    if (_single_front_thread_mode()) {
        return interval_us;
    }

    proc_time_fine_i floor_us = (proc_time_fine_i)TTL_PRESSURE_MT_GATE_MIN_US;
    uint32_t n_thread = _front_n_thread();
    if (n_thread >= 8u && floor_us < (proc_time_fine_i)180000) {
        floor_us = (proc_time_fine_i)180000;
    } else if (n_thread >= 4u && floor_us < (proc_time_fine_i)140000) {
        floor_us = (proc_time_fine_i)140000;
    }
    if (heap.heap_size >= (size_t)(32ULL << 30) &&
        floor_us < (proc_time_fine_i)170000) {
        floor_us = (proc_time_fine_i)170000;
    }
    return (interval_us < floor_us) ? floor_us : interval_us;
}

static inline bool
_ttl_pressure_reclaim_frontdoor_open(size_t sz)
{
    bool multi_front = !_single_front_thread_mode();
    uint32_t pressure_reclaim_fail_streak = TTL_PRESSURE_RECLAIM_MIN_FAIL_STREAK;
    if (heap.heap_size <= TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX &&
        pressure_reclaim_fail_streak > TTL_PRESSURE_RECLAIM_TINY_MIN_FAIL_STREAK) {
        pressure_reclaim_fail_streak = TTL_PRESSURE_RECLAIM_TINY_MIN_FAIL_STREAK;
    }
    if (heap.heap_size >= (size_t)(8ULL << 30) &&
        pressure_reclaim_fail_streak > 64u) {
        pressure_reclaim_fail_streak = 64u;
    } else if (heap.heap_size >= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MIN &&
               heap.heap_size <= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MAX &&
               pressure_reclaim_fail_streak >
                   TTL_PRESSURE_RECLAIM_MEDIUM_MIN_FAIL_STREAK) {
        pressure_reclaim_fail_streak =
            TTL_PRESSURE_RECLAIM_MEDIUM_MIN_FAIL_STREAK;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(32ULL << 30) &&
            pressure_reclaim_fail_streak > 20u) {
            pressure_reclaim_fail_streak = 20u;
        } else if (heap.heap_size >= (size_t)(16ULL << 30) &&
                   pressure_reclaim_fail_streak > 24u) {
            pressure_reclaim_fail_streak = 24u;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   pressure_reclaim_fail_streak > 28u) {
            pressure_reclaim_fail_streak = 28u;
        }
        /*
         * Mid heaps (2-8 GiB) are sensitive to reclaim scan frequency.
         * Keep reclaim as a late fallback there to protect steady set throughput.
         */
        if (heap.heap_size > (size_t)(2ULL << 30) &&
            heap.heap_size < (size_t)(8ULL << 30) &&
            pressure_reclaim_fail_streak < 192u) {
            pressure_reclaim_fail_streak = 192u;
        }
    }
    if (multi_front) {
        uint32_t mt_floor = _mt_reclaim_fail_streak_floor();
        if (pressure_reclaim_fail_streak > mt_floor) {
            pressure_reclaim_fail_streak = mt_floor;
        }
    }
    bool heap_expandable = mlog_heap_can_expand(sz);
    if (heap_expandable) {
        return false;
    }
    if (g_alloc_fail_streak < pressure_reclaim_fail_streak) {
        return false;
    }
    if (heap.heap_size >= (size_t)(48ULL * GiB) &&
        g_alloc_fail_streak < TTL_PRESSURE_RECLAIM_LARGE_HEAP_MIN_FAIL_STREAK_EFF) {
        return false;
    }

    proc_time_fine_i now_us = _mono_us();
    proc_time_fine_i fail_cooldown_us =
        (proc_time_fine_i)TTL_PRESSURE_RECLAIM_FAIL_COOLDOWN_US;
    if (heap.heap_size >= (size_t)(16ULL << 30) &&
        fail_cooldown_us > (proc_time_fine_i)80000) {
        fail_cooldown_us = (proc_time_fine_i)80000;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            fail_cooldown_us > (proc_time_fine_i)70000) {
            fail_cooldown_us = (proc_time_fine_i)70000;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   fail_cooldown_us > (proc_time_fine_i)90000) {
            fail_cooldown_us = (proc_time_fine_i)90000;
        }
        if (heap.heap_size > (size_t)(2ULL << 30) &&
            heap.heap_size < (size_t)(8ULL << 30) &&
            fail_cooldown_us < (proc_time_fine_i)200000) {
            fail_cooldown_us = (proc_time_fine_i)200000;
        }
    }
    if (g_last_ttl_pressure_reclaim_fail_at_us != 0 &&
        (now_us - g_last_ttl_pressure_reclaim_fail_at_us) <
            fail_cooldown_us) {
        return false;
    }

    proc_time_fine_i min_interval_us = (proc_time_fine_i)TTL_PRESSURE_RECLAIM_MIN_US;
    if (heap.heap_size <= TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX &&
        min_interval_us > (proc_time_fine_i)TTL_PRESSURE_RECLAIM_TINY_MIN_US) {
        min_interval_us = (proc_time_fine_i)TTL_PRESSURE_RECLAIM_TINY_MIN_US;
    } else if (heap.heap_size >= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MIN &&
               heap.heap_size <= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MAX &&
               min_interval_us >
                   (proc_time_fine_i)TTL_PRESSURE_RECLAIM_MEDIUM_MIN_US) {
        min_interval_us = (proc_time_fine_i)TTL_PRESSURE_RECLAIM_MEDIUM_MIN_US;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            min_interval_us > (proc_time_fine_i)70000) {
            min_interval_us = (proc_time_fine_i)70000;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   min_interval_us > (proc_time_fine_i)80000) {
            min_interval_us = (proc_time_fine_i)80000;
        }
        if (heap.heap_size > (size_t)(2ULL << 30) &&
            heap.heap_size < (size_t)(8ULL << 30) &&
            min_interval_us < (proc_time_fine_i)250000) {
            min_interval_us = (proc_time_fine_i)250000;
        }
    }
    if (multi_front) {
        min_interval_us = _mt_reclaim_interval_floor(min_interval_us);
    }
    return (now_us - g_last_ttl_pressure_reclaim_try_at_us) >= min_interval_us;
}

static inline bool
_ttl_postfail_reclaim_frontdoor_open(uint32_t log_id, size_t sz)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    bool multi_front = !_single_front_thread_mode();
    uint32_t fail_streak = TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MIN_FAIL_STREAK;
    if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX) {
        fail_streak = TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK;
        if (fail_streak > 24u) {
            fail_streak = 24u;
        }
    } else if (heap.heap_size >= (size_t)(16ULL << 30) &&
               fail_streak > 128u) {
        fail_streak = 128u;
    } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
               fail_streak > 128u) {
        fail_streak = 128u;
    } else if (heap.heap_size <= (size_t)(2ULL << 30) &&
               fail_streak > 64u) {
        fail_streak = 64u;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            fail_streak > 48u) {
            fail_streak = 48u;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   fail_streak > 64u) {
            fail_streak = 64u;
        }
        if (heap.heap_size > (size_t)(2ULL << 30) &&
            heap.heap_size < (size_t)(8ULL << 30) &&
            fail_streak < 160u) {
            fail_streak = 160u;
        }
    }
    if (g_alloc_fail_streak < fail_streak) {
        return false;
    }

    bool log_low =
        _log_unreclaimable_low_space(log_id, sz) ||
        _log_tiny_low_remaining(log_id, sz);
    if (!log_low && mlog_heap_can_expand(sz)) {
        return false;
    }

    proc_time_fine_i now_us = _mono_us();
    proc_time_fine_i postfail_min_us = (proc_time_fine_i)TTL_POSTFAIL_RECLAIM_MIN_US;
    if (heap.heap_size >= (size_t)(16ULL << 30) &&
        postfail_min_us > (proc_time_fine_i)60000) {
        postfail_min_us = (proc_time_fine_i)60000;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            postfail_min_us > (proc_time_fine_i)45000) {
            postfail_min_us = (proc_time_fine_i)45000;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   postfail_min_us > (proc_time_fine_i)60000) {
            postfail_min_us = (proc_time_fine_i)60000;
        }
        if (heap.heap_size > (size_t)(2ULL << 30) &&
            heap.heap_size < (size_t)(8ULL << 30) &&
            postfail_min_us < (proc_time_fine_i)220000) {
            postfail_min_us = (proc_time_fine_i)220000;
        }
    }
    return (now_us - g_last_ttl_postfail_reclaim_at_us) >=
           postfail_min_us;
}

static inline bool
_single_front_thread_mode(void)
{
    if (g_single_front_cached < 0) {
        g_single_front_cached =
            (mlog_options != NULL &&
             option_uint(&mlog_options->n_thread) <= 1) ? 1 : 0;
    }
    return g_single_front_cached != 0;
}

static inline bool
_mt_ttl_reclaim_gate_acquire(proc_time_fine_i now_us,
                             proc_time_fine_i min_interval_us)
{
    if (_single_front_thread_mode()) {
        return true;
    }

    proc_time_fine_i gate_us = _mt_reclaim_interval_floor(min_interval_us);

    uint64_t last = __atomic_load_n(&g_mt_ttl_reclaim_gate_us, __ATOMIC_RELAXED);
    while (true) {
        if (last != 0 &&
            (now_us - (proc_time_fine_i)last) < gate_us) {
            return false;
        }
        uint64_t expected = last;
        if (__atomic_compare_exchange_n(&g_mt_ttl_reclaim_gate_us, &expected,
                                        (uint64_t)now_us, false,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
            return true;
        }
        last = expected;
    }
}

static inline bool
_admit_doorkeeper_seen(uint64_t key_hash64)
{
    if (++g_admit_dk_ops >= ADMIT_DK_ROTATE_OPS) {
        g_admit_dk_ops = 0;
        cc_memcpy(g_admit_dk_prev, g_admit_dk_cur, sizeof(g_admit_dk_cur));
        cc_memset(g_admit_dk_cur, 0, sizeof(g_admit_dk_cur));
    }

    uint64_t h1 = key_hash64;
    uint64_t h2 = key_hash64 ^ (key_hash64 >> 33) ^ (key_hash64 >> 11);
    uint32_t b1 = (uint32_t)(h1 & (uint64_t)(ADMIT_DK_BITS - 1u));
    uint32_t b2 = (uint32_t)(h2 & (uint64_t)(ADMIT_DK_BITS - 1u));
    uint32_t w1 = b1 >> 6;
    uint32_t w2 = b2 >> 6;
    uint64_t m1 = 1ULL << (b1 & 63u);
    uint64_t m2 = 1ULL << (b2 & 63u);

    bool seen = (((g_admit_dk_cur[w1] | g_admit_dk_prev[w1]) & m1) != 0) &&
                (((g_admit_dk_cur[w2] | g_admit_dk_prev[w2]) & m2) != 0);

    g_admit_dk_cur[w1] |= m1;
    g_admit_dk_cur[w2] |= m2;
    return seen;
}

static inline bool
_inplace_doorkeeper_seen(uint64_t key_hash64)
{
    if (++g_inplace_dk_ops >= INPLACE_DK_ROTATE_OPS) {
        g_inplace_dk_ops = 0;
        cc_memcpy(g_inplace_dk_prev, g_inplace_dk_cur, sizeof(g_inplace_dk_cur));
        cc_memset(g_inplace_dk_cur, 0, sizeof(g_inplace_dk_cur));
    }

    uint64_t h1 = key_hash64;
    uint64_t h2 = key_hash64 ^ (key_hash64 >> 29) ^ (key_hash64 >> 13);
    uint32_t b1 = (uint32_t)(h1 & (uint64_t)(INPLACE_DK_BITS - 1u));
    uint32_t b2 = (uint32_t)(h2 & (uint64_t)(INPLACE_DK_BITS - 1u));
    uint32_t w1 = b1 >> 6;
    uint32_t w2 = b2 >> 6;
    uint64_t m1 = 1ULL << (b1 & 63u);
    uint64_t m2 = 1ULL << (b2 & 63u);

    bool seen = (((g_inplace_dk_cur[w1] | g_inplace_dk_prev[w1]) & m1) != 0) &&
                (((g_inplace_dk_cur[w2] | g_inplace_dk_prev[w2]) & m2) != 0);

    g_inplace_dk_cur[w1] |= m1;
    g_inplace_dk_cur[w2] |= m2;
    return seen;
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
_log_rref_dec(struct mlog *log)
{
    if (log == NULL) {
        return;
    }
    __atomic_fetch_sub(&log->r_refcount, 1, __ATOMIC_RELAXED);
}

static inline uint32_t
_sparse_reclaim_fail_streak_threshold(void)
{
    if (_single_front_thread_mode() &&
        heap.heap_size >= (size_t)(32ULL * GiB)) {
        return (heap.heap_size >= (size_t)(64ULL * GiB)) ? 16u : 32u;
    }
    if (heap.heap_size >= (size_t)(64ULL * GiB)) {
        return 128u;
    }
    if (heap.heap_size >= (size_t)(32ULL * GiB)) {
        return 256u;
    }
    return FORCE_RECLAIM_SPARSE_FAIL_STREAK;
}

static inline uint32_t
_emergency_reclaim_fail_streak_threshold(void)
{
    if (_single_front_thread_mode() &&
        heap.heap_size >= (size_t)(32ULL * GiB)) {
        return (heap.heap_size >= (size_t)(64ULL * GiB)) ? 16u : 32u;
    }
    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
        return 8u;
    }
    if (heap.heap_size <= (size_t)(6ULL * GiB)) {
        return 96u;
    }
    if (heap.heap_size <= (size_t)(16ULL * GiB)) {
        return 2048u;
    }
    if (heap.heap_size >= (size_t)(64ULL * GiB)) {
        return 256u;
    }
    if (heap.heap_size >= (size_t)(32ULL * GiB)) {
        return 512u;
    }
    return ALLOC_FAIL_EMERGENCY_STREAK;
}

static inline uint32_t
_alloc_fail_streak_after_pressure_success(size_t need_sz)
{
    if (mlog_heap_can_expand(need_sz)) {
        return 0u;
    }
    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
        return 24u;
    }
    if (heap.heap_size <= (size_t)(6ULL * GiB)) {
        return 12u;
    }
    return 0u;
}

static inline bool
_log_fast_route_writable(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (log->accessible == 0) {
        return false;
    }
    if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return false;
    }
    if (__atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0) {
        return false;
    }
    return true;
}

static inline bool
_selective_compact_heap_eligible(void)
{
    return heap.heap_size <= (size_t)(5ULL * GiB) ||
           (heap.heap_size >= SELECTIVE_COMPACT_EXT_HEAP_MIN &&
            heap.heap_size <= SELECTIVE_COMPACT_MAX_HEAP);
}

static inline uint32_t
_force_reclaim_light_live_max(void)
{
    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
        return (uint32_t)(8 * MiB);
    }
    if (heap.heap_size <= (size_t)(6ULL * GiB)) {
        return (uint32_t)(2 * MiB);
    }
    if (heap.heap_size <= (size_t)(16ULL * GiB)) {
        return (uint32_t)(4 * MiB);
    }
    return (uint32_t)FORCE_RECLAIM_LIGHT_LIVE_MAX;
}

static inline bool
_log_fast_reserve_eligible(uint32_t log_id, size_t need_sz)
{
    if (!_log_fast_route_writable(log_id)) {
        return false;
    }
    size_t cap = _log_capacity_fast(log_id);
    size_t offset_limit = (size_t)UINT32_MAX;
    if (offset_limit > (size_t)ITEM_FAST_RESERVE_CAP_GUARD_BYTES) {
        offset_limit -= (size_t)ITEM_FAST_RESERVE_CAP_GUARD_BYTES;
    }
    if (cap > offset_limit) {
        cap = offset_limit;
    }
    uint32_t woff =
        __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    return ((size_t)woff + need_sz <= cap);
}

static inline size_t
_log_fast_remaining_bytes(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return 0;
    }
    size_t cap = _log_capacity_fast(log_id);
    size_t offset_limit = (size_t)UINT32_MAX;
    if (offset_limit > (size_t)ITEM_FAST_RESERVE_CAP_GUARD_BYTES) {
        offset_limit -= (size_t)ITEM_FAST_RESERVE_CAP_GUARD_BYTES;
    }
    if (cap > offset_limit) {
        cap = offset_limit;
    }
    uint32_t woff =
        __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    if ((size_t)woff >= cap) {
        return 0;
    }
    return cap - (size_t)woff;
}

static inline size_t
_log_capacity_fast(uint32_t log_id)
{
    if (log_id >= heap.n_log) {
        return 0;
    }
    const size_t *caps = g_log_capacity_arr_cached;
    if (caps == NULL) {
        caps = mlog_log_capacity_array();
        g_log_capacity_arr_cached = caps;
        if (caps == NULL) {
            return 0;
        }
    }
    return __atomic_load_n(&caps[log_id], __ATOMIC_RELAXED);
}

static inline __attribute__((always_inline)) struct item *
_try_log_reserve_item(uint32_t log_id, size_t sz, bool single_front_thread)
{
    if (single_front_thread) {
        return log_reserve_item_fast(log_id, sz);
    }
    if (!_log_fast_reserve_eligible(log_id, sz)) {
        return NULL;
    }
    return log_reserve_item(log_id, sz);
}

#if MLOG_BOTTLENECK_OBSERVE
static inline void
_obs_note_primary_fast_fail_reason(int32_t log_id, size_t need_sz)
{
    if (log_id < 0 || log_id >= (int32_t)heap.n_log) {
        MLOG_OBS_INC(g_obs_primary_fail_other);
        return;
    }

    uint32_t lid = (uint32_t)log_id;
    struct mlog *log = &heap.mlogs[lid];
    if (log->accessible == 0 ||
        __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0 ||
        __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0) {
        MLOG_OBS_INC(g_obs_primary_fail_gc_or_reloc);
        return;
    }

    if (_log_fast_remaining_bytes(lid) < need_sz) {
        MLOG_OBS_INC(g_obs_primary_fail_capacity);
        return;
    }

    MLOG_OBS_INC(g_obs_primary_fail_other);
}
#else
static inline void
_obs_note_primary_fast_fail_reason(int32_t log_id, size_t need_sz)
{
    (void)log_id;
    (void)need_sz;
}
#endif

static inline uint32_t
_alloc_fail_gc_req_streak_threshold(void)
{
    if (heap.heap_size >= (size_t)(64ULL * GiB)) {
        return 64u;
    }
    return 8u;
}

static inline void
_reclaim_log_diag_note_pick(uint32_t log_id, reclaim_pick_reason_e reason)
{
    (void)log_id;
    (void)reason;
}

static inline void
_reclaim_log_diag_note_tail_sched(uint32_t log_id)
{
    (void)log_id;
}

static inline void
_reclaim_log_diag_note_emergency_try(uint32_t log_id)
{
    (void)log_id;
}

static inline void
_reclaim_log_diag_note_emergency_hot_skip(uint32_t log_id)
{
    (void)log_id;
}

static inline void
_reclaim_log_diag_note_emergency_sched_front(uint32_t log_id)
{
    (void)log_id;
}

static inline void
_reclaim_log_diag_note_emergency_sched_tail(uint32_t log_id)
{
    (void)log_id;
}

static inline void
_reclaim_log_diag_note_emergency_erase(uint32_t log_id, bool ok,
                                       uint32_t live_bytes,
                                       uint32_t write_offset)
{
    (void)log_id;
    (void)ok;
    (void)live_bytes;
    (void)write_offset;
}

static inline bool
_li_should_record(uint32_t log_id, uint32_t exp_time)
{
    if (exp_time == 0 || log_id >= heap.n_log) {
        return false;
    }

    uint32_t ctr = g_li_insert_counter++;
    uint32_t steady_shift = LI_INSERT_DOWNSAMPLE_SHIFT;
    if (_single_front_thread_mode()) {
        steady_shift += 3u;
    }
    uint32_t steady_mask = (1u << steady_shift) - 1u;
    /*
     * Keep set hot path minimal under normal operation: avoid per-set capacity
     * and write-offset probes unless allocator is already seeing pressure.
     */
    if (g_alloc_fail_streak == 0) {
        if ((ctr & steady_mask) != 0) {
            return false;
        }

        size_t cap = _log_capacity_fast(log_id);
        if (cap == 0) {
            return false;
        }
        uint32_t woff =
            __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
        size_t used = (woff > cap) ? cap : (size_t)woff;
        size_t remaining = cap - used;
        size_t active_th = cap / LI_ACTIVE_REMAINING_RATIO;
        if (active_th < LI_ACTIVE_REMAINING_MIN) {
            active_th = LI_ACTIVE_REMAINING_MIN;
        }
        return remaining <= active_th;
    }

    size_t cap = _log_capacity_fast(log_id);
    if (cap == 0) {
        return false;
    }

    uint32_t woff = __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    size_t used = (woff > cap) ? cap : (size_t)woff;
    size_t remaining = cap - used;

    /* Preserve GC precision under memory pressure. */
    size_t pressure_threshold = cap / 8;
    if (pressure_threshold < (64 * KiB)) {
        pressure_threshold = (64 * KiB);
    }
    if (remaining <= pressure_threshold) {
        size_t severe_threshold = cap / 32;
        if (severe_threshold < (32 * KiB)) {
            severe_threshold = (32 * KiB);
        }
        if (remaining <= severe_threshold) {
            if (g_alloc_fail_streak < 8) {
                return true;
            }
            uint32_t severe_shift = LI_INSERT_SEVERE_SHIFT;
            if (_single_front_thread_mode()) {
                severe_shift += 1u;
            }
            uint32_t s_mask = (1u << severe_shift) - 1u;
            return (ctr & s_mask) == 0;
        }
        uint32_t p_mask = (1u << LI_INSERT_PRESSURE_SHIFT) - 1u;
        return (ctr & p_mask) == 0;
    }

    return (ctr & steady_mask) == 0;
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
_key_hash64(const struct bstring *key)
{
    if (key != NULL && key->data != NULL && key->len == sizeof(uint64_t)) {
        uint64_t bits = 0;
        cc_memcpy(&bits, key->data, sizeof(uint64_t));
        return _xxh64_8_seed0(bits);
    }
    return XXH64(key->data, (size_t)key->len, 0);
}

static inline uint64_t
_key_hash64_get_cached(const struct bstring *key)
{
    if (key == NULL || key->data == NULL || key->len != sizeof(uint64_t)) {
        return _key_hash64(key);
    }

    uint64_t key_bits = 0;
    cc_memcpy(&key_bits, key->data, sizeof(uint64_t));
    if (g_get_hash_cache_valid != 0 && g_get_hash_cache_key == key_bits) {
        return g_get_hash_cache_hv;
    }

    uint64_t hv = _xxh64_8_seed0(key_bits);
    g_get_hash_cache_key = key_bits;
    g_get_hash_cache_hv = hv;
    g_get_hash_cache_valid = 1;
    return hv;
}

static void
_item_define(struct item *it, const struct bstring *key,
                     const struct bstring *val, uint8_t olen,
                     uint32_t exp_time, uint32_t log_id, size_t sz)
{
    it->olen = olen;
    it->deleted = 0;
    it->is_num = 0;
    it->klen = key->len;
    it->expiration_time = exp_time;
    it->log_id = log_id;
    it->reserved[0] = 0;
    
    cc_memcpy(item_key(it), key->data, key->len);

    if(val != NULL) {
        if (!g_replay_skip_value_copy) {
            cc_memcpy(item_val(it), val->data, val->len);
        }
    }
    it->vlen = (val == NULL) ? 0 : val->len;
    
    
    struct mlog *curr_mlog = &heap.mlogs[log_id];
    if (_single_front_thread_mode()) {
        curr_mlog->n_total_items += 1;
        curr_mlog->n_live_items += 1;
        curr_mlog->live_bytes += (uint32_t)sz;
    } else {
        __atomic_add_fetch(&curr_mlog->n_total_items, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&curr_mlog->n_live_items, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&(curr_mlog->live_bytes), sz, __ATOMIC_RELAXED);
    }
}

void
item_replay_skip_value_copy(bool skip)
{
    g_replay_skip_value_copy = skip;
}

static inline bool
_try_inplace_update_existing(struct item **it_p,
                             const struct bstring *key,
                             const struct bstring *val,
                             uint32_t vlen, uint8_t olen,
                             uint32_t exp_time, uint64_t key_hash64,
                             bool single_front, bool heap_can_expand)
{
    if (it_p == NULL || key == NULL || val == NULL) {
        return false;
    }
    if (!single_front || !hashtable_lock_free_mode()) {
        return false;
    }
    if (heap.heap_size > INPLACE_UPDATE_MAX_HEAP) {
        return false;
    }
    bool bypass_inplace_dk =
        (!heap_can_expand) ||
        (g_alloc_fail_streak >= ADMIT_DK_PRESSURE_STREAK) ||
        (heap.heap_size >= (size_t)(2ULL << 30) &&
         heap.heap_size <= (size_t)(6ULL << 30));
    if (!bypass_inplace_dk &&
        !_inplace_doorkeeper_seen(key_hash64)) {
        return false;
    }

    uint32_t log_id = UINT32_MAX;
    struct item *old =
        hashtable_get_ref_prehashed(key->data, key->len, key_hash64, &log_id, NULL);
    if (old == NULL) {
        return false;
    }
    if (log_id >= heap.n_log) {
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (old->log_id != log_id) {
        _log_wref_dec(log);
        return false;
    }
    proc_time_i now = _item_get_now_cached();
    bool eligible =
        (log->accessible != 0) &&
        (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) == 0) &&
        (__atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) == 0) &&
        !item_is_deleted(old) &&
        !item_is_expired(old, now) &&
        old->olen == olen &&
        old->klen == key->len &&
        old->vlen == vlen;

    if (!eligible) {
        _log_wref_dec(log);
        return false;
    }

    if (!g_replay_skip_value_copy) {
        cc_memcpy(item_val(old), val->data, val->len);
    }
    old->expiration_time = exp_time;
    old->deleted = 0;
    old->is_num = 0;

    g_last_reserved_inplace_update = 1;
    g_last_reserved_item = old;
    g_last_reserved_hv = key_hash64;
    *it_p = old;
    return true;
}

static int32_t
_find_max_remaining_log(uint32_t exclude_log_id, size_t need_sz,
                        const bool *tried)
{
    int32_t best = -1;
    size_t best_remaining = 0;
    uint32_t best_live = 0;
    uint32_t best_write = 0;
    bool best_init = false;

    bool single_front_thread = _single_front_thread_mode();
    bool need_heap_lock = !hashtable_lock_free_mode() && !single_front_thread;
    if (need_heap_lock) {
        mlog_heap_rdlock();
    }
    for (uint32_t i = 0; i < heap.n_log; i++) {
        if (i == exclude_log_id) {
            continue;
        }
        if (tried != NULL && tried[i]) {
            continue;
        }
        if (heap.mlogs[i].accessible == 0) {
            continue;
        }
        if (__atomic_load_n(&heap.mlogs[i].gc_in_progress, __ATOMIC_RELAXED) != 0) {
            continue;
        }
        size_t cap = _log_capacity_fast(i);
        uint32_t woff =
            __atomic_load_n(&heap.mlogs[i].write_offset, __ATOMIC_RELAXED);
        size_t remaining = (woff >= cap) ? 0 : (cap - woff);
        uint32_t live_bytes =
            __atomic_load_n(&heap.mlogs[i].live_bytes, __ATOMIC_RELAXED);
        size_t unreclaimable_th = ALLOC_UNRECLAIMABLE_REMAINING_MIN;
        if (cap / ALLOC_UNRECLAIMABLE_REMAINING_RATIO > unreclaimable_th) {
            unreclaimable_th = cap / ALLOC_UNRECLAIMABLE_REMAINING_RATIO;
        }
        if (need_sz > 0 && (need_sz << 1) > unreclaimable_th) {
            unreclaimable_th = need_sz << 1;
        }
        if (remaining <= unreclaimable_th &&
            !mlog_gc_backup_can_fit_quick(i)) {
            continue;
        }
        if (need_sz > 0 && remaining < need_sz) {
            continue;
        }
        if (!best_init) {
            best_remaining = remaining;
            best_live = live_bytes;
            best_write = woff;
            best = (int32_t)i;
            best_init = true;
            continue;
        }

        bool better = false;
        if (woff == 0 && best_write != 0) {
            better = true;
        } else if (woff != 0 && best_write != 0) {
            uint64_t cur_num = (uint64_t)live_bytes * (uint64_t)best_write;
            uint64_t best_num = (uint64_t)best_live * (uint64_t)woff;
            if (cur_num < best_num) {
                better = true;
            } else if (cur_num == best_num && remaining > best_remaining) {
                better = true;
            }
        } else if (woff == best_write && remaining > best_remaining) {
            better = true;
        }

        if (better) {
            best_remaining = remaining;
            best_live = live_bytes;
            best_write = woff;
            best = (int32_t)i;
        }
    }
    if (need_heap_lock) {
        mlog_heap_rdunlock();
    }

    return best;
}

static int32_t
_find_best_dead_reclaim_log(uint32_t exclude_log_id, size_t need_sz,
                            const bool *tried)
{
    int32_t best = -1;
    size_t best_dead = 0;
    size_t best_potential = 0;
    uint32_t best_live = UINT32_MAX;

    bool single_front_thread = _single_front_thread_mode();
    bool need_heap_lock = !hashtable_lock_free_mode() && !single_front_thread;
    if (need_heap_lock) {
        mlog_heap_rdlock();
    }

    for (uint32_t i = 0; i < heap.n_log; i++) {
        if (i == exclude_log_id) {
            continue;
        }
        if (tried != NULL && tried[i]) {
            continue;
        }
        struct mlog *log = &heap.mlogs[i];
        if (log->accessible == 0) {
            continue;
        }
        if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0 ||
            __atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0 ||
            __atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0) {
            continue;
        }

        size_t cap = _log_capacity_fast(i);
        if (cap == 0) {
            continue;
        }
        uint32_t woff =
            __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
        uint32_t live =
            __atomic_load_n(&log->live_bytes, __ATOMIC_RELAXED);
        size_t remaining = (woff >= cap) ? 0 : (cap - woff);
        if (need_sz > 0 && remaining >= need_sz) {
            if (best < 0 || remaining > best_potential) {
                best = (int32_t)i;
                best_dead = 0;
                best_potential = remaining;
                best_live = live;
            }
            continue;
        }
        if (woff <= live) {
            continue;
        }

        size_t dead = (size_t)(woff - live);
        size_t potential = remaining;
        if (dead > SIZE_MAX - potential) {
            potential = SIZE_MAX;
        } else {
            potential += dead;
        }
        if (need_sz > 0 && potential < need_sz) {
            continue;
        }

        if (best < 0 ||
            dead > best_dead ||
            (dead == best_dead &&
             (potential > best_potential ||
              (potential == best_potential && live < best_live)))) {
            best = (int32_t)i;
            best_dead = dead;
            best_potential = potential;
            best_live = live;
        }
    }

    if (need_heap_lock) {
        mlog_heap_rdunlock();
    }
    return best;
}

static int32_t
_find_first_fit_log_rr(uint32_t exclude_log_id, size_t need_sz,
                       const bool *tried, uint32_t probe_budget,
                       uint64_t start_seed)
{
    if (heap.n_log == 0 || probe_budget == 0) {
        return -1;
    }

    uint32_t nlog = heap.n_log;
    uint64_t mix = start_seed ^ (start_seed >> 33) ^ (start_seed >> 17);
    uint32_t start =
        (g_fallback_rr_cursor + (uint32_t)(mix % (uint64_t)nlog)) % nlog;
    uint32_t probe_cnt = (probe_budget > nlog) ? nlog : probe_budget;
    for (uint32_t n = 0; n < probe_cnt; n++) {
        uint32_t i = (start + n) % nlog;
        if (i == exclude_log_id) {
            continue;
        }
        if (tried != NULL && tried[i]) {
            continue;
        }
        if (heap.mlogs[i].accessible == 0) {
            continue;
        }
        if (__atomic_load_n(&heap.mlogs[i].gc_in_progress, __ATOMIC_RELAXED) != 0) {
            continue;
        }
        if (_log_tiny_low_remaining(i, need_sz) ||
            _log_unreclaimable_low_space(i, need_sz)) {
            continue;
        }

        size_t cap = _log_capacity_fast(i);
        if (cap == 0) {
            continue;
        }
        uint32_t woff =
            __atomic_load_n(&heap.mlogs[i].write_offset, __ATOMIC_RELAXED);
        size_t remaining = (woff >= cap) ? 0 : (cap - woff);
        if (need_sz > 0 && remaining < need_sz) {
            continue;
        }

        g_fallback_rr_cursor = (i + 1u) % nlog;
        return (int32_t)i;
    }

    g_fallback_rr_cursor = (start + probe_cnt) % nlog;
    return -1;
}

static inline bool
_log_unreclaimable_low_space(uint32_t log_id, size_t need_sz)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    uint32_t woff = 0;
    bool has_woff = false;
    if (heap.n_log > 0 && heap.n_log <= 64) {
        if (g_backup_fit_cache_nlog != heap.n_log) {
            cc_memset(g_backup_fit_cache_valid, 0,
                      sizeof(g_backup_fit_cache_valid));
            g_backup_fit_cache_nlog = heap.n_log;
        }

        woff = __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
        has_woff = true;
        uint32_t woff_q = woff >> BACKUP_FIT_CACHE_SHIFT;
        if (!(g_backup_fit_cache_valid[log_id] != 0 &&
              g_backup_fit_cache_woff_q[log_id] == woff_q)) {
            bool can_fit = mlog_gc_backup_can_fit_quick(log_id);
            g_backup_fit_cache_woff_q[log_id] = woff_q;
            g_backup_fit_cache_canfit[log_id] = can_fit ? 1u : 0u;
            g_backup_fit_cache_valid[log_id] = 1u;
        }
        if (g_backup_fit_cache_canfit[log_id] != 0) {
            return false;
        }
    } else if (mlog_gc_backup_can_fit_quick(log_id)) {
        return false;
    }

    size_t cap = _log_capacity_fast(log_id);
    if (cap == 0) {
        return false;
    }

    if (!has_woff) {
        woff = __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    }
    size_t remaining = (woff >= cap) ? 0 : (cap - woff);
    size_t th = ALLOC_UNRECLAIMABLE_REMAINING_MIN;
    size_t ratio_th = cap / ALLOC_UNRECLAIMABLE_REMAINING_RATIO;
    if (ratio_th > th) {
        th = ratio_th;
    }
    size_t need_th = need_sz << 1;
    if (need_th > th) {
        th = need_th;
    }
    return remaining <= th;
}

static inline bool
_log_tiny_low_remaining(uint32_t log_id, size_t need_sz)
{
    if (log_id >= heap.n_log) {
        return false;
    }
    size_t cap = _log_capacity_fast(log_id);
    if (cap == 0 || cap > LOG_TINY_ALLOC_SKIP_CAP) {
        return false;
    }

    uint32_t woff =
        __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    size_t remaining = (woff >= cap) ? 0 : (cap - woff);
    size_t min_remaining = need_sz;
    if (min_remaining < LOG_TINY_ALLOC_MIN_REMAINING) {
        min_remaining = LOG_TINY_ALLOC_MIN_REMAINING;
    }
    return remaining < min_remaining;
}

static inline void
_fallback_log_cache_prepare(void)
{
    if (heap.n_log == 0 || heap.n_log > 64) {
        return;
    }
    if (g_fallback_log_cache_nlog == heap.n_log) {
        return;
    }
    cc_memset(g_fallback_log_cache_by_base, 0xff,
              sizeof(g_fallback_log_cache_by_base));
    cc_memset(g_fallback_log_cache_until_by_base, 0,
              sizeof(g_fallback_log_cache_until_by_base));
    g_fallback_log_cache_nlog = heap.n_log;
}

static inline int32_t
_fallback_log_cache_slot(int32_t base_log_id)
{
    if (heap.n_log == 0 || heap.n_log > 64) {
        return -1;
    }
    if (base_log_id < 0 || base_log_id >= (int32_t)heap.n_log) {
        return -1;
    }
    return base_log_id;
}

static inline void
_fallback_log_cache_update(int32_t base_log_id, int32_t log_id,
                           proc_time_fine_i now_us)
{
    if (log_id < 0 || log_id >= (int32_t)heap.n_log) {
        return;
    }
    _fallback_log_cache_prepare();
    int32_t slot = _fallback_log_cache_slot(base_log_id);
    if (slot >= 0) {
        g_fallback_log_cache_by_base[slot] = log_id;
        g_fallback_log_cache_until_by_base[slot] =
            now_us + FALLBACK_LOG_CACHE_US;
        return;
    }
    g_fallback_log_cache_id = log_id;
    g_fallback_log_cache_until_us = now_us + FALLBACK_LOG_CACHE_US;
}

static inline void
_fallback_log_cache_update_fast(int32_t base_log_id, int32_t log_id)
{
    if (log_id < 0 || log_id >= (int32_t)heap.n_log) {
        return;
    }
    _fallback_log_cache_prepare();
    int32_t slot = _fallback_log_cache_slot(base_log_id);
    if (slot >= 0) {
        g_fallback_log_cache_by_base[slot] = log_id;
        return;
    }
    g_fallback_log_cache_id = log_id;
}

static int32_t
_fallback_log_cache_pick(int32_t base_log_id, size_t need_sz, const bool *tried,
                         proc_time_fine_i now_us)
{
    _fallback_log_cache_prepare();
    int32_t slot = _fallback_log_cache_slot(base_log_id);
    bool use_slot = (slot >= 0);
    int32_t cached = use_slot ? g_fallback_log_cache_by_base[slot]
                              : g_fallback_log_cache_id;
    proc_time_fine_i cache_until = use_slot
        ? g_fallback_log_cache_until_by_base[slot]
        : g_fallback_log_cache_until_us;
    if ((cached < 0 || cached >= (int32_t)heap.n_log) &&
        g_fallback_log_cache_id >= 0 &&
        g_fallback_log_cache_id < (int32_t)heap.n_log &&
        g_fallback_log_cache_id != base_log_id) {
        use_slot = false;
        cached = g_fallback_log_cache_id;
        cache_until = g_fallback_log_cache_until_us;
    }
    if (cached < 0 || cached >= (int32_t)heap.n_log) {
        return -1;
    }
    if (cached == base_log_id) {
        return -1;
    }
    if (tried != NULL && cached < 64 && tried[cached]) {
        return -1;
    }
    if (now_us >= cache_until) {
        if (use_slot && slot >= 0) {
            g_fallback_log_cache_by_base[slot] = -1;
            g_fallback_log_cache_until_by_base[slot] = 0;
        }
        return -1;
    }
    if (heap.mlogs[cached].accessible == 0) {
        return -1;
    }
    if (__atomic_load_n(&heap.mlogs[cached].gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return -1;
    }
    if (_log_tiny_low_remaining((uint32_t)cached, need_sz)) {
        return -1;
    }
    if (_log_unreclaimable_low_space((uint32_t)cached, need_sz)) {
        return -1;
    }
    size_t cap = _log_capacity_fast((uint32_t)cached);
    if (cap == 0) {
        return -1;
    }
    uint32_t woff =
        __atomic_load_n(&heap.mlogs[cached].write_offset, __ATOMIC_RELAXED);
    size_t remaining = (woff >= cap) ? 0 : (cap - woff);
    if (need_sz > 0 && remaining < need_sz) {
        return -1;
    }
    return cached;
}

static int32_t
_fallback_log_cache_pick_fast(int32_t base_log_id, size_t need_sz)
{
    _fallback_log_cache_prepare();
    int32_t slot = _fallback_log_cache_slot(base_log_id);
    int32_t cached = (slot >= 0) ? g_fallback_log_cache_by_base[slot]
                                 : g_fallback_log_cache_id;
    if ((cached < 0 || cached >= (int32_t)heap.n_log) &&
        g_fallback_log_cache_id >= 0 &&
        g_fallback_log_cache_id < (int32_t)heap.n_log &&
        g_fallback_log_cache_id != base_log_id) {
        cached = g_fallback_log_cache_id;
    }
    if (cached < 0 || cached >= (int32_t)heap.n_log) {
        return -1;
    }
    if (cached == base_log_id) {
        return -1;
    }
    if (heap.mlogs[cached].accessible == 0) {
        return -1;
    }
    if (__atomic_load_n(&heap.mlogs[cached].gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return -1;
    }
    if (!_log_fast_reserve_eligible((uint32_t)cached, need_sz)) {
        return -1;
    }
    return cached;
}

static int32_t
_pick_best_ehr_log_candidate(uint32_t exp_time, uint32_t key_hash,
                             size_t need_sz, int32_t base_log_id)
{
    if (exp_time == 0 || heap.n_log <= 1) {
        return base_log_id;
    }

    uint32_t cands[4];
    uint32_t n_cands = 0;
    static const uint32_t salts[4] = {
        0u, 0x9E3779B1u, 0x85EBCA77u, 0xC2B2AE3Du
    };
    for (uint32_t i = 0; i < 4u; i++) {
        uint32_t h = key_hash + salts[i];
        uint32_t cand = EHR_get_node(exp_time, h);
        if (cand >= heap.n_log) {
            continue;
        }
        bool dup = false;
        for (uint32_t j = 0; j < n_cands; j++) {
            if (cands[j] == cand) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            cands[n_cands++] = cand;
        }
    }
    if (n_cands == 0) {
        return base_log_id;
    }

    int32_t best = -1;
    size_t best_rem = 0;
    for (uint32_t i = 0; i < n_cands; i++) {
        uint32_t cand = cands[i];
        if (!_log_fast_reserve_eligible(cand, need_sz)) {
            continue;
        }
        size_t rem = _log_fast_remaining_bytes(cand);
        if (rem < need_sz) {
            continue;
        }
        if (best < 0 || rem > best_rem) {
            best = (int32_t)cand;
            best_rem = rem;
        }
    }

    return (best >= 0) ? best : base_log_id;
}

static int32_t
_find_force_reclaim_log(int32_t prefer_log_id, uint32_t fail_streak)
{
    g_last_reclaim_pick_reason = RECLAIM_PICK_NONE;
    bool small_heap_mode = (heap.heap_size <= (size_t)(6ULL * GiB));
    uint32_t sparse_fail_streak = _sparse_reclaim_fail_streak_threshold();
    proc_time_fine_i now_us = 0;
    bool check_avoid = false;
        if (heap.n_log <= 64) {
            if (g_reclaim_avoid_nlog != heap.n_log) {
                cc_memset(g_reclaim_avoid_until_us, 0,
                      sizeof(g_reclaim_avoid_until_us));
                g_reclaim_avoid_nlog = heap.n_log;
            }
        now_us = _mono_us_coarse();
        check_avoid = true;
    }
    int32_t best_sparse = -1;
    uint32_t best_sparse_live_pct = UINT32_MAX;
    uint32_t best_sparse_live = UINT32_MAX;
    uint32_t best_sparse_write = 0;
    bool best_sparse_init = false;

    int32_t best_light = -1;
    uint32_t best_light_live = UINT32_MAX;
    uint32_t best_light_write = UINT32_MAX;
    bool best_light_init = false;
    int32_t best_light_nontiny = -1;
    uint32_t best_light_nontiny_live = UINT32_MAX;
    uint32_t best_light_nontiny_write = UINT32_MAX;
    bool best_light_nontiny_init = false;

    int32_t best = -1;
    uint32_t best_live = UINT32_MAX;
    uint32_t best_write = UINT32_MAX;
    bool best_init = false;

    for (uint32_t i = 0; i < heap.n_log; i++) {
        struct mlog *log = &heap.mlogs[i];
        if (check_avoid && i < 64 &&
            now_us < g_reclaim_avoid_until_us[i]) {
            continue;
        }
        if (log->accessible == 0) {
            continue;
        }
        if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
            continue;
        }
        size_t cap = _log_capacity_fast(i);
        if (cap <= LOG_TINY_ALLOC_SKIP_CAP) {
            continue;
        }
        uint32_t write_offset =
            __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
        if (write_offset < FORCE_RECLAIM_MIN_WRITE) {
            continue;
        }
        uint32_t live_bytes =
            __atomic_load_n(&log->live_bytes, __ATOMIC_RELAXED);

        if (fail_streak >= sparse_fail_streak &&
            (int32_t)i != prefer_log_id &&
            cap >= FORCE_RECLAIM_SPARSE_MIN_CAP &&
            write_offset >= FORCE_RECLAIM_SPARSE_MIN_WRITE &&
            live_bytes < write_offset &&
            live_bytes <= (small_heap_mode
                               ? FORCE_RECLAIM_SPARSE_SMALL_LIVE_MAX
                               : FORCE_RECLAIM_SPARSE_LIVE_MAX)) {
            uint32_t sparse_live_pct_limit;
            if (small_heap_mode) {
                sparse_live_pct_limit =
                    (cap >= FORCE_RECLAIM_SPARSE_XL_CAP)
                        ? FORCE_RECLAIM_SPARSE_SMALL_XL_LIVE_PCT
                        : FORCE_RECLAIM_SPARSE_SMALL_LIVE_PCT;
            } else {
                sparse_live_pct_limit =
                    (cap >= FORCE_RECLAIM_SPARSE_XL_CAP)
                        ? FORCE_RECLAIM_SPARSE_XL_LIVE_PCT
                        : FORCE_RECLAIM_SPARSE_LIVE_PCT;
            }
            uint32_t live_pct = (uint32_t)(((uint64_t)live_bytes * 100ULL) /
                                           (uint64_t)write_offset);
            if (live_pct <= sparse_live_pct_limit) {
                if (!best_sparse_init ||
                    live_pct < best_sparse_live_pct ||
                    (live_pct == best_sparse_live_pct &&
                     (live_bytes < best_sparse_live ||
                      (live_bytes == best_sparse_live &&
                       write_offset > best_sparse_write)))) {
                    best_sparse = (int32_t)i;
                    best_sparse_live_pct = live_pct;
                    best_sparse_live = live_bytes;
                    best_sparse_write = write_offset;
                    best_sparse_init = true;
                }
                continue;
            }
        }

        if (live_bytes <= FORCE_RECLAIM_LIGHT_LIVE_MAX) {
            if (!best_light_init) {
                best_light = (int32_t)i;
                best_light_live = live_bytes;
                best_light_write = write_offset;
                best_light_init = true;
            } else if (live_bytes < best_light_live ||
                       (live_bytes == best_light_live &&
                        (write_offset < best_light_write ||
                         ((int32_t)i == prefer_log_id &&
                          write_offset == best_light_write)))) {
                best_light = (int32_t)i;
                best_light_live = live_bytes;
                best_light_write = write_offset;
            }
            if (cap >= (size_t)FORCE_RECLAIM_LIGHT_TINY_CAP_GUARD) {
                if (!best_light_nontiny_init) {
                    best_light_nontiny = (int32_t)i;
                    best_light_nontiny_live = live_bytes;
                    best_light_nontiny_write = write_offset;
                    best_light_nontiny_init = true;
                } else if (live_bytes < best_light_nontiny_live ||
                           (live_bytes == best_light_nontiny_live &&
                            (write_offset < best_light_nontiny_write ||
                             ((int32_t)i == prefer_log_id &&
                              write_offset == best_light_nontiny_write)))) {
                    best_light_nontiny = (int32_t)i;
                    best_light_nontiny_live = live_bytes;
                    best_light_nontiny_write = write_offset;
                }
            }

            continue;
        }

        if (!best_init) {
            best = (int32_t)i;
            best_live = live_bytes;
            best_write = write_offset;
            best_init = true;
            continue;
        }

        if (live_bytes < best_live ||
            (live_bytes == best_live &&
             (write_offset < best_write ||
              ((int32_t)i == prefer_log_id &&
               write_offset == best_write)))) {
            best = (int32_t)i;
            best_live = live_bytes;
            best_write = write_offset;
        }

    }

    if (best_sparse_init) {
        g_last_reclaim_pick_reason = RECLAIM_PICK_SPARSE;
        return best_sparse;
    }

    if (fail_streak >= sparse_fail_streak) {
        if (best_light_nontiny_init && best_light_nontiny != prefer_log_id) {
            g_last_reclaim_pick_reason = RECLAIM_PICK_LIGHT;
            return best_light_nontiny;
        }
        if (best_light_init && best_light != prefer_log_id) {
            g_last_reclaim_pick_reason = RECLAIM_PICK_LIGHT;
            return best_light;
        }
        if (best_init && best != prefer_log_id) {
            g_last_reclaim_pick_reason = RECLAIM_PICK_OTHER;
            return best;
        }
        return -1;
    }

    if (best_light_init) {
        if (fail_streak >= ALLOC_FAIL_EMERGENCY_STREAK &&
            best_light_nontiny_init &&
            best_light_nontiny != prefer_log_id) {
            g_last_reclaim_pick_reason = RECLAIM_PICK_LIGHT;
            return best_light_nontiny;
        }
        g_last_reclaim_pick_reason = RECLAIM_PICK_LIGHT;
        return best_light;
    }

    if (best_init) {
        g_last_reclaim_pick_reason = RECLAIM_PICK_OTHER;
    }
    return best;
}

static int32_t
_allow_emergency_reclaim_erase(uint32_t log_id, uint32_t fail_streak)
{
    if (log_id >= heap.n_log) {
        return false;
    }

    uint32_t write_offset =
        __atomic_load_n(&heap.mlogs[log_id].write_offset, __ATOMIC_RELAXED);
    uint32_t live_bytes =
        __atomic_load_n(&heap.mlogs[log_id].live_bytes, __ATOMIC_RELAXED);
    size_t cap = _log_capacity_fast(log_id);
    bool tiny_heap_mode = (heap.heap_size <= (size_t)(1ULL * GiB));
    bool medium_heap_mode =
        (!tiny_heap_mode && heap.heap_size <= (size_t)(6ULL * GiB));
    bool large_heap_mode = (heap.heap_size >= (size_t)(32ULL * GiB));
    bool xlarge_heap_mode = (heap.heap_size >= (size_t)(96ULL * GiB));
    uint32_t sparse_fail_streak = _sparse_reclaim_fail_streak_threshold();
    uint32_t light_live_max = _force_reclaim_light_live_max();
    uint32_t dense_live_pct_limit = EMERGENCY_RECLAIM_DENSE_LIVE_PCT;
    if (tiny_heap_mode) {
        dense_live_pct_limit = 55u;
    } else if (medium_heap_mode) {
        /*
         * Keep foreground whole-log erase conservative on mid-size heaps:
         * allow only near-empty victims to avoid throughput collapse.
         */
        dense_live_pct_limit = 55u;
    } else if (heap.heap_size <= (size_t)(16ULL * GiB)) {
        dense_live_pct_limit = 65u;
    }
    if (fail_streak >= EMERGENCY_RECLAIM_OVERRIDE_FAIL_STREAK) {
        return live_bytes <= EMERGENCY_RECLAIM_OVERRIDE_MAX_LIVE_BYTES;
    }
    if (large_heap_mode) {
        if (!xlarge_heap_mode) {
            return false;
        }
        /*
         * On very large heaps, allow whole-log erase only for clearly cold,
         * sparse logs under sustained pressure. This keeps erase cheap while
         * avoiding hot-shard wipe amplification.
         */
        uint32_t min_fail_streak = 48u;
        uint32_t max_live_bytes = (32 * MiB);
        uint32_t max_live_pct = 50u;
        if (fail_streak < min_fail_streak) {
            return false;
        }
        if (write_offset < FORCE_RECLAIM_SPARSE_MIN_WRITE ||
            cap < FORCE_RECLAIM_SPARSE_MIN_CAP) {
            return false;
        }
        if (live_bytes > max_live_bytes) {
            return false;
        }
        uint32_t live_pct = 100u;
        if (write_offset > 0 && live_bytes < write_offset) {
            live_pct = (uint32_t)(((uint64_t)live_bytes * 100ULL) /
                                  (uint64_t)write_offset);
        }
        return live_pct <= max_live_pct;
    }
    if (!tiny_heap_mode && !medium_heap_mode &&
        cap <= (size_t)FORCE_RECLAIM_LIGHT_TINY_CAP_GUARD) {
        return false;
    }
    if (write_offset < EMERGENCY_RECLAIM_MIN_WRITE) {
        return false;
    }
    if (write_offset < FORCE_RECLAIM_MIN_WRITE) {
        return false;
    }
    if (tiny_heap_mode &&
        live_bytes > light_live_max) {
        uint32_t live_pct = 100u;
        if (write_offset > 0 && live_bytes < write_offset) {
            live_pct = (uint32_t)(((uint64_t)live_bytes * 100ULL) /
                                  (uint64_t)write_offset);
        }
        if ((fail_streak >= 128u && live_pct <= 80u) ||
            (fail_streak >= 64u && live_pct <= 70u) ||
            (fail_streak >= 32u && live_pct <= 60u)) {
            return true;
        }
    }
    /*
     * Default to protecting live data: only allow whole-log emergency erase
     * for small-live logs, or under very high sustained allocation pressure.
     */
    if (live_bytes > light_live_max) {
        uint32_t sparse_live_max = (tiny_heap_mode || medium_heap_mode)
                                       ? FORCE_RECLAIM_SPARSE_SMALL_LIVE_MAX
                                       : FORCE_RECLAIM_SPARSE_LIVE_MAX;
        uint32_t sparse_live_pct_limit = 0;
        if (tiny_heap_mode || medium_heap_mode) {
            sparse_live_pct_limit =
                (cap >= FORCE_RECLAIM_SPARSE_XL_CAP)
                    ? FORCE_RECLAIM_SPARSE_SMALL_XL_LIVE_PCT
                    : FORCE_RECLAIM_SPARSE_SMALL_LIVE_PCT;
        } else {
            sparse_live_pct_limit =
                (cap >= FORCE_RECLAIM_SPARSE_XL_CAP)
                    ? FORCE_RECLAIM_SPARSE_XL_LIVE_PCT
                    : FORCE_RECLAIM_SPARSE_LIVE_PCT;
        }
        if (fail_streak < sparse_fail_streak) {
            return false;
        }
        if (write_offset < FORCE_RECLAIM_SPARSE_MIN_WRITE) {
            return false;
        }
        if (cap < FORCE_RECLAIM_SPARSE_MIN_CAP) {
            return false;
        }
        if (live_bytes > sparse_live_max) {
            return false;
        }
        uint32_t sparse_live_pct = (uint32_t)(((uint64_t)live_bytes * 100ULL) /
                                              (uint64_t)write_offset);
        return sparse_live_pct <= sparse_live_pct_limit;
    }

    uint32_t live_pct = 100u;
    if (write_offset > 0) {
        if (live_bytes >= write_offset) {
            live_pct = 100u;
        } else {
            live_pct = (uint32_t)(((uint64_t)live_bytes * 100ULL) /
                                  (uint64_t)write_offset);
        }
    }
    return live_pct < dense_live_pct_limit;
}

static inline bool
_allow_reclaim_tail_gc(uint32_t log_id, proc_time_fine_i now_us)
{
    (void)now_us;
    if (log_id >= heap.n_log) {
        return false;
    }
    return mlog_gc_backup_can_fit_quick(log_id);
}

static inline proc_time_fine_i
_emergency_large_noerase_avoid_us(uint32_t fail_streak)
{
    if (fail_streak >= EMERGENCY_LARGE_NOERASE_SEVERE_FAIL_STREAK) {
        return (proc_time_fine_i)EMERGENCY_LARGE_NOERASE_AVOID_SEVERE_US;
    }
    return (proc_time_fine_i)EMERGENCY_LARGE_NOERASE_AVOID_US;
}

static inline proc_time_fine_i
_emergency_large_noerase_tail_cooldown_us(uint32_t fail_streak)
{
    if (fail_streak >= EMERGENCY_LARGE_NOERASE_SEVERE_FAIL_STREAK) {
        return (proc_time_fine_i)EMERGENCY_LARGE_NOERASE_TAIL_COOLDOWN_SEVERE_US;
    }
    return (proc_time_fine_i)EMERGENCY_LARGE_NOERASE_TAIL_COOLDOWN_US;
}

static inline void
_hint_front_gc_if_low_space(int32_t log_id, size_t need_sz)
{
    if (log_id < 0 || log_id >= (int32_t)heap.n_log) {
        return;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (log->accessible == 0 ||
        __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
        return;
    }
    size_t cap = _log_capacity_fast((uint32_t)log_id);
    if (cap == 0) {
        return;
    }
    if (cap <= LOG_TINY_ALLOC_SKIP_CAP) {
        return;
    }

    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    size_t remaining = (woff >= cap) ? 0 : (cap - woff);

    size_t threshold = need_sz << 1;
    if (threshold < (64 * KiB)) {
        threshold = (64 * KiB);
    }
    size_t ratio_threshold =
        mlog_heap_can_expand(need_sz) ? (cap / 16) : (cap / 8);
    if (ratio_threshold > threshold) {
        threshold = ratio_threshold;
    }
    if (remaining > threshold) {
        return;
    }

    proc_time_fine_i now_us = _mono_us();
    bool force_gc = false;
    size_t force_threshold = threshold / 2;
    size_t hard_need = need_sz + (16 * KiB);
    if (force_threshold < hard_need) {
        force_threshold = hard_need;
    }
    if (!mlog_heap_can_expand(need_sz) && remaining <= force_threshold) {
        force_gc = true;
    }
    bool can_fit = mlog_gc_backup_can_fit_quick((uint32_t)log_id);
    if (!can_fit) {
        return;
    }

    /*
     * Avoid repeatedly issuing front-GC requests for logs that were recently
     * classified as no-benefit by the GC thread.
     */
    proc_time_i now_sec = time_proc_sec();
    proc_time_i last_no_benefit =
        __atomic_load_n(&log->last_no_benefit_gc_at, __ATOMIC_RELAXED);
    if (last_no_benefit != 0 &&
        (now_sec - last_no_benefit) < (proc_time_i)LOG_GC_NO_BENEFIT_INTERVAL) {
        return;
    }
    proc_time_i last_gc =
        __atomic_load_n(&log->garbage_collection_at, __ATOMIC_RELAXED);
    if (last_gc != 0 &&
        (now_sec - last_gc) < (proc_time_i)LOG_GC_MIN_INTERVAL) {
        return;
    }

    if ((now_us - g_last_gc_hint_any_us) < GC_HINT_ANY_LOG_MIN_US) {
        if (force_gc &&
            (now_us - g_last_gc_force_at_us) >= GC_HINT_FORCE_MIN_US) {
            g_last_gc_force_at_us = now_us;
            mlog_schedule_gc((uint32_t)log_id);
        }
        return;
    }
    if (g_last_gc_hint_log_id == log_id &&
        (now_us - g_last_gc_hint_at_us) < GC_HINT_SAME_LOG_MIN_US) {
        if (force_gc &&
            (now_us - g_last_gc_force_at_us) >= GC_HINT_FORCE_MIN_US) {
            g_last_gc_force_at_us = now_us;
            mlog_schedule_gc((uint32_t)log_id);
        }
        return;
    }

    g_last_gc_hint_any_us = now_us;
    g_last_gc_hint_log_id = log_id;
    g_last_gc_hint_at_us = now_us;
    mlog_schedule_gc((uint32_t)log_id);
}

static struct item *
_try_fg_compact_candidates_for_insert(size_t sz, int32_t orig_log_id,
                                      bool single_front_thread,
                                      int32_t *hit_log_id)
{
    if (hit_log_id != NULL) {
        *hit_log_id = -1;
    }
    if (orig_log_id < 0 || orig_log_id >= (int32_t)heap.n_log) {
        return NULL;
    }
    if (heap.n_log == 0 || heap.n_log > 64) {
        return NULL;
    }
    if (mlog_effective_no_gc_fast()) {
        return NULL;
    }
    if (mlog_heap_can_expand(sz)) {
        return NULL;
    }

    uint32_t min_fail_streak = FG_INSERT_COMPACT_MIN_FAIL_STREAK;
    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
        min_fail_streak = FG_INSERT_COMPACT_TINY_MIN_FAIL_STREAK;
    } else if (heap.heap_size <= (size_t)(6ULL * GiB)) {
        min_fail_streak = FG_INSERT_COMPACT_SMALL_MIN_FAIL_STREAK;
    } else if (heap.heap_size >= (size_t)(16ULL << 30)) {
        min_fail_streak = FG_INSERT_COMPACT_LARGE_MIN_FAIL_STREAK;
    }
    if (!single_front_thread &&
        heap.heap_size >= (size_t)(16ULL << 30)) {
        return NULL;
    }
    if (g_alloc_fail_streak < min_fail_streak) {
        return NULL;
    }

    proc_time_fine_i now_us = _mono_us();
    proc_time_fine_i cooldown_us = (proc_time_fine_i)FG_INSERT_COMPACT_COOLDOWN_US;
    if (heap.heap_size <= (size_t)(1ULL * GiB) &&
        cooldown_us > (proc_time_fine_i)200000) {
        cooldown_us = (proc_time_fine_i)200000;
    } else if (heap.heap_size <= (size_t)(6ULL * GiB) &&
               cooldown_us < (proc_time_fine_i)800000) {
        cooldown_us = (proc_time_fine_i)800000;
    } else if (heap.heap_size >= (size_t)(16ULL << 30) &&
               cooldown_us < (proc_time_fine_i)800000) {
        cooldown_us = (proc_time_fine_i)800000;
    }
    uint32_t wait_us = FG_INSERT_COMPACT_WAIT_US;
    if (heap.heap_size <= (size_t)(1ULL * GiB) &&
        wait_us < 200u) {
        wait_us = 200u;
    } else if (heap.heap_size >= (size_t)(16ULL << 30) &&
               wait_us > 120u) {
        wait_us = 120u;
    }

    if (g_fg_insert_compact_nlog != heap.n_log) {
        cc_memset(g_fg_insert_compact_cooldown_until_us, 0,
                  sizeof(g_fg_insert_compact_cooldown_until_us));
        g_fg_insert_compact_nlog = heap.n_log;
    }
    if (g_fg_insert_compact_global_until_us != 0 &&
        now_us < g_fg_insert_compact_global_until_us) {
        return NULL;
    }

    int32_t compact_logs[4];
    uint32_t compact_n = 0;
#define PUSH_COMPACT_LOG(_id)                                                  \
    do {                                                                       \
        int32_t _cand = (_id);                                                 \
        if (_cand >= 0 && _cand < (int32_t)heap.n_log) {                      \
            bool _dup = false;                                                 \
            for (uint32_t _i = 0; _i < compact_n; _i++) {                     \
                if (compact_logs[_i] == _cand) {                               \
                    _dup = true;                                               \
                    break;                                                     \
                }                                                              \
            }                                                                  \
            if (!_dup && compact_n < 4u) {                                     \
                compact_logs[compact_n++] = _cand;                             \
            }                                                                  \
        }                                                                      \
    } while (0)

    PUSH_COMPACT_LOG(orig_log_id);
    PUSH_COMPACT_LOG(_fallback_log_cache_pick(orig_log_id, sz, NULL, now_us));
    PUSH_COMPACT_LOG(_find_force_reclaim_log(orig_log_id, g_alloc_fail_streak));
    PUSH_COMPACT_LOG(
        _find_best_dead_reclaim_log((uint32_t)orig_log_id, sz, NULL));
    if (g_alloc_fail_streak >= (min_fail_streak + 64u)) {
        PUSH_COMPACT_LOG(_find_max_remaining_log((uint32_t)orig_log_id, sz, NULL));
    }

#undef PUSH_COMPACT_LOG

    for (uint32_t ci = 0; ci < compact_n; ci++) {
        int32_t compact_log_id = compact_logs[ci];
        if (compact_log_id < 0 || compact_log_id >= (int32_t)heap.n_log) {
            continue;
        }
        struct mlog *log = &heap.mlogs[compact_log_id];
        if (log->accessible == 0 ||
            __atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
            continue;
        }

        proc_time_fine_i cooldown_until =
            g_fg_insert_compact_cooldown_until_us[compact_log_id];
        if (cooldown_until != 0 && now_us < cooldown_until) {
            continue;
        }

        struct item *it = log_reserve_item((uint32_t)compact_log_id, sz);
        if (it != NULL) {
            if (hit_log_id != NULL) {
                *hit_log_id = compact_log_id;
            }
            return it;
        }

        size_t cap = _log_capacity_fast((uint32_t)compact_log_id);
        if (cap == 0) {
            g_fg_insert_compact_cooldown_until_us[compact_log_id] =
                now_us + cooldown_us;
            continue;
        }

        uint32_t woff =
            __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
        uint32_t live =
            __atomic_load_n(&log->live_bytes, __ATOMIC_RELAXED);
        uint32_t dead = (woff > live) ? (woff - live) : 0u;
        size_t remaining = (woff >= cap) ? 0 : (cap - woff);
        if (remaining >= sz) {
            g_fg_insert_compact_cooldown_until_us[compact_log_id] =
                now_us + (cooldown_us >> 1);
            continue;
        }

        uint32_t min_dead_pct = 55u;
        if (heap.heap_size <= (size_t)(1ULL * GiB)) {
            min_dead_pct = 45u;
        } else if (heap.heap_size <= (size_t)(6ULL * GiB)) {
            min_dead_pct = 50u;
        } else if (heap.heap_size <= (size_t)(16ULL * GiB)) {
            min_dead_pct = 55u;
        } else if (heap.heap_size >= (size_t)(32ULL * GiB)) {
            min_dead_pct = 60u;
        }
        uint32_t dead_pct = 0u;
        if (woff > 0 && dead > 0) {
            dead_pct =
                (uint32_t)(((uint64_t)dead * 100ULL) / (uint64_t)woff);
        }

        uint32_t min_dead = (uint32_t)(cap / 8u);
        if (min_dead < (4 * MiB)) {
            min_dead = (4 * MiB);
        } else if (min_dead > (64 * MiB)) {
            min_dead = (64 * MiB);
        }
        size_t need_x8 = (sz <= (SIZE_MAX >> 3)) ? (sz << 3) : SIZE_MAX;
        if (need_x8 < (size_t)UINT32_MAX && (uint32_t)need_x8 > min_dead) {
            min_dead = (uint32_t)need_x8;
        }
        uint32_t min_write = (uint32_t)(cap / 4u);
        if (min_write < (16 * MiB)) {
            min_write = (16 * MiB);
        }
        if (woff < min_write || dead < min_dead || dead_pct < min_dead_pct) {
            g_fg_insert_compact_cooldown_until_us[compact_log_id] =
                now_us + (cooldown_us >> 1);
            continue;
        }

        MLOG_OBS_INC(g_obs_item_alloc_fg_compact_attempt);
        bool allow_ttl_evict =
            (heap.heap_size >= (size_t)(8ULL << 30)) &&
            !mlog_heap_can_expand(sz);
        if (compact_item_on_log_for_insert_quick((uint32_t)compact_log_id,
                                                 sz, wait_us, allow_ttl_evict)) {
            it = log_reserve_item((uint32_t)compact_log_id, sz);
            if (it != NULL) {
                if (hit_log_id != NULL) {
                    *hit_log_id = compact_log_id;
                }
                g_fg_insert_compact_global_until_us = now_us + (cooldown_us >> 1);
                MLOG_OBS_INC(g_obs_item_alloc_fg_compact_hit);
                g_fg_insert_compact_cooldown_until_us[compact_log_id] =
                    now_us + cooldown_us;
                return it;
            }
        }
        g_fg_insert_compact_global_until_us = now_us + (cooldown_us >> 1);
        g_fg_insert_compact_cooldown_until_us[compact_log_id] =
            now_us + cooldown_us;
    }

    return NULL;
}

static struct item *
_item_alloc(size_t sz, int32_t *log_id, bool skip_orig_direct,
            uint64_t route_hash)
{
    struct item *it;
    int32_t orig_log_id = *log_id;
    int32_t alt_log_id;
    proc_time_fine_i now_us = 0;
    bool have_now_us = false;
#define ENSURE_NOW_US()                                                        \
    do {                                                                       \
        if (!have_now_us) {                                                    \
            now_us = _mono_us();                                               \
            have_now_us = true;                                                \
        }                                                                      \
    } while (0)
    bool single_front_thread = _single_front_thread_mode();
    bool multi_front_thread = !single_front_thread;
    uint64_t rr_seed = (heap.heap_size >= (size_t)(16ULL << 30)) ? route_hash : 0u;
    MLOG_OBS_INC(g_obs_item_alloc_calls);

    if (heap.n_log == 0) {
        MLOG_ALLOC_INCR(item_alloc_ex);
        return NULL;
    }
    if (orig_log_id < 0 || orig_log_id >= (int32_t)heap.n_log) {
        MLOG_ALLOC_INCR(item_alloc_ex);
        return NULL;
    }

    bool skip_orig_nospace = false;
    bool heap_can_expand_now = mlog_heap_can_expand(sz);
    bool fast_space_probe =
        (heap.heap_size <= (size_t)(6ULL * GiB)) &&
        !mlog_heap_can_expand(sz) &&
        (g_alloc_fail_streak >= 8);
    if (heap.n_log <= 64) {
        if (g_log_nospace_nlog != heap.n_log) {
            cc_memset(g_log_nospace_until_us, 0, sizeof(g_log_nospace_until_us));
            g_log_nospace_nlog = heap.n_log;
        }
        if (orig_log_id < 64) {
            proc_time_fine_i no_space_until =
                g_log_nospace_until_us[orig_log_id];
            if (no_space_until != 0) {
                ENSURE_NOW_US();
                if (now_us < no_space_until) {
                    skip_orig_nospace = true;
                } else {
                    g_log_nospace_until_us[orig_log_id] = 0;
                }
            }
        }
    }

    bool orig_gc_busy =
        __atomic_load_n(&heap.mlogs[orig_log_id].gc_in_progress, __ATOMIC_RELAXED) != 0;
    bool orig_unreclaim_low =
        _log_unreclaimable_low_space((uint32_t)orig_log_id, sz);
    if (_log_tiny_low_remaining((uint32_t)orig_log_id, sz)) {
        skip_orig_nospace = true;
    }
    if (orig_unreclaim_low) {
        skip_orig_nospace = true;
    }

    /* 1) Try original log directly when not blocked by GC. */
    if (!orig_gc_busy && !skip_orig_nospace && !skip_orig_direct) {
        it = log_reserve_item((uint32_t)orig_log_id, sz);
        if (it != NULL) {
            *log_id = orig_log_id;
            if (heap.n_log <= 64 && orig_log_id < 64) {
                g_log_nospace_until_us[orig_log_id] = 0;
            }
            g_alloc_fail_streak = 0;
            MLOG_ALLOC_INCR(item_alloc);
            MLOG_OBS_INC(g_obs_item_alloc_orig_hit);
            return it;
        }
        orig_gc_busy =
            __atomic_load_n(&heap.mlogs[orig_log_id].gc_in_progress, __ATOMIC_RELAXED) != 0;
        if (!orig_gc_busy) {
            if (heap.n_log <= 64 && orig_log_id < 64) {
                proc_time_fine_i cooldown = LOG_NO_SPACE_COOLDOWN_US;
                if (_log_unreclaimable_low_space((uint32_t)orig_log_id, sz)) {
                    cooldown = LOG_NO_SPACE_UNRECLAIMABLE_COOLDOWN_US;
                }
                ENSURE_NOW_US();
                g_log_nospace_until_us[orig_log_id] = now_us + cooldown;
            }
            _hint_front_gc_if_low_space(orig_log_id, sz);
        }
    }

    /* 2) One expansion attempt on original log, then retry once. */
    if (!orig_gc_busy && !orig_unreclaim_low &&
        heap_can_expand_now &&
        log_expand_by_size((uint32_t)orig_log_id, sz)) {
        it = log_reserve_item((uint32_t)orig_log_id, sz);
        if (it != NULL) {
            *log_id = orig_log_id;
            g_alloc_fail_streak = 0;
            MLOG_ALLOC_INCR(item_alloc);
            MLOG_OBS_INC(g_obs_item_alloc_expand_hit);
            return it;
        }
    }

    /*
     * Under sustained allocation pressure (with GC enabled), proactively reclaim
     * on the failing origin log when it is near full and has meaningful dead
     * bytes. This serves as a bounded foreground assist to reduce allocator
     * thrashing while background GC catches up.
     */
    uint32_t fg_assist_streak = 16u;
    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
        if (fg_assist_streak < 20u) {
            fg_assist_streak = 20u;
        }
    } else if (heap.heap_size <= (size_t)(6ULL * GiB) &&
               fg_assist_streak > 12u) {
        fg_assist_streak = 12u;
    }
    if (!orig_gc_busy &&
        !mlog_effective_no_gc_fast() &&
        !heap_can_expand_now &&
        single_front_thread &&
        g_alloc_fail_streak >= fg_assist_streak &&
        heap.heap_size >= (size_t)(256ULL * MiB) &&
        heap.heap_size <= (size_t)(16ULL * GiB) &&
        heap.n_log <= 64 &&
        orig_log_id < 64) {
        if (g_nogc_compact_nlog != heap.n_log) {
            cc_memset(g_nogc_compact_cooldown_until_us, 0,
                      sizeof(g_nogc_compact_cooldown_until_us));
            g_nogc_compact_nlog = heap.n_log;
        }
        ENSURE_NOW_US();
        proc_time_fine_i cooldown_until =
            g_nogc_compact_cooldown_until_us[orig_log_id];
        if (cooldown_until == 0 || now_us >= cooldown_until) {
            uint32_t orig_u = (uint32_t)orig_log_id;
            size_t cap = _log_capacity_fast(orig_u);
            uint32_t woff =
                __atomic_load_n(&heap.mlogs[orig_u].write_offset, __ATOMIC_RELAXED);
            uint32_t live =
                __atomic_load_n(&heap.mlogs[orig_u].live_bytes, __ATOMIC_RELAXED);
            uint32_t dead = (woff > live) ? (woff - live) : 0u;
            size_t remaining = (woff >= cap) ? 0 : (cap - woff);
            uint32_t min_dead = NOGC_COMPACT_MIN_DEAD_BYTES;
            uint32_t min_write = NOGC_COMPACT_MIN_WRITE;
            uint32_t min_dead_pct = NOGC_COMPACT_MIN_DEAD_PCT;
            uint32_t erase_live_max = NOGC_ERASE_MAX_LIVE_BYTES;
            proc_time_fine_i compact_cooldown_us =
                (proc_time_fine_i)NOGC_COMPACT_COOLDOWN_US;
            if (heap.heap_size <= (size_t)(1ULL * GiB)) {
                /*
                 * On small heaps with many logs, per-log capacity can be well
                 * below fixed thresholds (e.g. 10~30 MiB). Use cap-relative
                 * gates so foreground compact can actually trigger.
                 */
                min_write = (32 * MiB);
                uint32_t cap_based_min_write = (uint32_t)(cap * 3u / 4u);
                if (cap_based_min_write < (2 * MiB)) {
                    cap_based_min_write = (2 * MiB);
                }
                if (min_write > cap_based_min_write) {
                    min_write = cap_based_min_write;
                }

                if (min_dead > (4 * MiB)) {
                    min_dead = (4 * MiB);
                }
                uint32_t cap_based_min_dead = (uint32_t)(cap / 12u);
                if (cap_based_min_dead < (256 * KiB)) {
                    cap_based_min_dead = (256 * KiB);
                }
                if (min_dead > cap_based_min_dead) {
                    min_dead = cap_based_min_dead;
                }
                min_dead_pct = 22u;
                erase_live_max = (4 * MiB);
                compact_cooldown_us = (proc_time_fine_i)300000;
            } else if (heap.heap_size > (size_t)(2ULL * GiB) &&
                       heap.heap_size <= (size_t)(6ULL * GiB)) {
                /*
                 * Small/medium heaps are sensitive to set drops. Trigger
                 * foreground compact earlier to reclaim dead bytes instead of
                 * forcing admission failures.
                 */
                min_write = (32 * MiB);
                if (min_dead > (16 * MiB)) {
                    min_dead = (16 * MiB);
                }
                min_dead_pct = 35u;
                erase_live_max = (2 * MiB);
                compact_cooldown_us = (proc_time_fine_i)1200000;
            } else if (heap.heap_size > (size_t)(6ULL * GiB) &&
                       heap.heap_size <= (size_t)(16ULL * GiB)) {
                /*
                 * Mid-size heaps (e.g. trace7 wss/largemem): background GC can lag
                 * behind set bursts once logs get near full. Allow slightly more
                 * frequent and less conservative quick compact to reduce set drops
                 * without wiping hot live data.
                 */
                min_write = (96 * MiB);
                if (min_dead > (64 * MiB)) {
                    min_dead = (64 * MiB);
                }
                min_dead_pct = 55u;
                /* Allow only near-empty logs to be erased in foreground. */
                erase_live_max = (4 * MiB);
                compact_cooldown_us = (proc_time_fine_i)1000000;
            }
            size_t need_x16 = (sz <= (SIZE_MAX >> 4)) ? (sz << 4) : SIZE_MAX;
            if (need_x16 < (size_t)UINT32_MAX && (uint32_t)need_x16 > min_dead) {
                min_dead = (uint32_t)need_x16;
            }
            uint32_t dead_pct = 0;
            if (woff > 0 && dead > 0) {
                dead_pct =
                    (uint32_t)(((uint64_t)dead * 100ULL) / (uint64_t)woff);
            }
            bool can_quick_erase =
                dead_pct >= 80u &&
                live <= erase_live_max;
            bool can_compact = dead_pct >= min_dead_pct;
            bool enough_dead_for_regular = (dead >= min_dead);
            uint32_t selective_fg_streak = 24u;
            if (heap.heap_size <= (size_t)(1ULL * GiB) &&
                selective_fg_streak > 48u) {
                selective_fg_streak = 48u;
            } else if (heap.heap_size <= (size_t)(5ULL * GiB) &&
                       selective_fg_streak > 64u) {
                selective_fg_streak = 64u;
            }
            bool can_selective =
                !mlog_heap_can_expand(sz) &&
                g_alloc_fail_streak >= selective_fg_streak &&
                cap > 0 &&
                woff >= min_write &&
                remaining < sz;
            uint32_t min_dead_selective = min_dead >> 1;
            uint32_t sz_x8 =
                (sz > (size_t)(UINT32_MAX >> 3)) ? UINT32_MAX : (uint32_t)(sz << 3);
            if (min_dead_selective < sz_x8) {
                min_dead_selective = sz_x8;
            }
            bool enough_dead_for_selective = dead >= min_dead_selective;
            bool try_regular_reclaim =
                cap > 0 &&
                woff >= min_write &&
                remaining < sz &&
                enough_dead_for_regular &&
                (can_quick_erase || can_compact);
            bool try_selective_reclaim =
                can_selective &&
                enough_dead_for_selective;
            if (try_regular_reclaim || try_selective_reclaim) {
                bool reclaimed = false;
                if (try_regular_reclaim && can_quick_erase) {
                    MLOG_OBS_INC(g_obs_item_alloc_fg_compact_attempt);
                    reclaimed = erase_all_item_on_log_quick(orig_u, NOGC_COMPACT_WAIT_US);
                } else if (try_regular_reclaim && can_compact) {
                    MLOG_OBS_INC(g_obs_item_alloc_fg_compact_attempt);
                    reclaimed = compact_all_item_on_log_quick(orig_u, NOGC_COMPACT_WAIT_US);
                }
                if (reclaimed) {
                    it = log_reserve_item(orig_u, sz);
                    if (it != NULL) {
                        *log_id = orig_log_id;
                        g_alloc_fail_streak = 0;
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_item_alloc_fg_compact_hit);
                        return it;
                    }
                }
                if (!reclaimed && try_selective_reclaim) {
                    MLOG_OBS_INC(g_obs_item_alloc_fg_compact_attempt);
                    reclaimed = compact_item_on_log_for_insert_quick(
                        orig_u, sz, NOGC_COMPACT_WAIT_US, true);
                    if (reclaimed) {
                        it = log_reserve_item(orig_u, sz);
                        if (it != NULL) {
                            *log_id = orig_log_id;
                            g_alloc_fail_streak = 0;
                            MLOG_ALLOC_INCR(item_alloc);
                            MLOG_OBS_INC(g_obs_item_alloc_fg_compact_hit);
                            return it;
                        }
                    }
                }
                g_nogc_compact_cooldown_until_us[orig_log_id] =
                    now_us + compact_cooldown_us;
            }
        }
    }

    /*
     * 3) Probe multiple fallback logs (largest remaining first). This avoids
     * spurious set drops when the single best log is transiently unavailable.
     */
    if (heap.n_log <= 64) {
            bool tried[64] = {false};
            tried[orig_log_id] = true;
            uint32_t max_tries = LOG_ALLOC_MAX_LOG_TRIES;
            if (max_tries == 0) {
                max_tries = 1;
            }
            if (heap.heap_size <= SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX &&
                g_alloc_fail_streak >= TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK &&
                max_tries > 3u) {
                max_tries = 3u;
            }
            if (!mlog_heap_can_expand(sz)) {
                if (heap.heap_size >= (size_t)(8ULL << 30) &&
                    max_tries > 3u) {
                    max_tries = 3u;
                }
                uint32_t low_fail_try_cap = single_front_thread ? 8u : 5u;
                if (g_alloc_fail_streak < 8 && max_tries > low_fail_try_cap) {
                    max_tries = low_fail_try_cap;
                }
                if (fast_space_probe) {
                    uint32_t pressure_try_cap = 2u;
                    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
                        pressure_try_cap = (g_alloc_fail_streak >= 64u) ? 6u : 4u;
                    } else if (heap.heap_size <= (size_t)(5ULL * GiB)) {
                        pressure_try_cap = (g_alloc_fail_streak >= 64u) ? 6u : 4u;
                    } else if (g_alloc_fail_streak >= 64u) {
                        pressure_try_cap = 6u;
                    } else if (g_alloc_fail_streak >= 16u) {
                        pressure_try_cap = 4u;
                    } else {
                        pressure_try_cap = 3u;
                    }
                    if (max_tries > pressure_try_cap) {
                        max_tries = pressure_try_cap;
                    }
                }
            }
            if (!single_front_thread &&
                heap.heap_size >= (size_t)(16ULL << 30)) {
                uint32_t n_thread = _front_n_thread();
                uint32_t mt_try_cap = 3u;
                if (n_thread >= 8u) {
                    if (g_alloc_fail_streak >= 256u) {
                        mt_try_cap = 1u;
                    } else if (g_alloc_fail_streak >= 64u) {
                        mt_try_cap = 2u;
                    } else {
                        mt_try_cap = 3u;
                    }
                } else if (n_thread >= 4u && g_alloc_fail_streak >= 128u) {
                    mt_try_cap = 2u;
                }
                if (max_tries > mt_try_cap) {
                    max_tries = mt_try_cap;
                }
            }
            uint32_t max_possible = heap.n_log - 1;
            if (max_tries > max_possible) {
                max_tries = max_possible;
            }
            for (uint32_t t = 0; t < max_tries; t++) {
                bool can_expand_now = mlog_heap_can_expand(sz);
                size_t need_sz = can_expand_now ? 0 : sz;
                ENSURE_NOW_US();
                alt_log_id = _fallback_log_cache_pick(orig_log_id, need_sz, tried, now_us);
                if (alt_log_id < 0) {
                    bool mt_rr_probe =
                        !single_front_thread &&
                        heap.heap_size >= (size_t)(16ULL << 30) &&
                        !can_expand_now;
                    if (fast_space_probe || mt_rr_probe) {
                        uint32_t rr_budget = max_tries;
                        if (rr_budget == 0u) {
                            rr_budget = 1u;
                        }
                        if (mt_rr_probe && rr_budget > 4u) {
                            rr_budget = 4u;
                        }
                        alt_log_id = _find_first_fit_log_rr(
                            (uint32_t)orig_log_id, need_sz, tried, rr_budget,
                            rr_seed);
                    }
                }
                if (alt_log_id < 0) {
                    bool strict_mt_scan_budget =
                        !single_front_thread &&
                        heap.heap_size >= (size_t)(16ULL << 30);
                    bool allow_full_scan =
                        !strict_mt_scan_budget || t == 0u ||
                        g_alloc_fail_streak < 32u;
                    if (allow_full_scan) {
                        alt_log_id = _find_max_remaining_log(
                            (uint32_t)orig_log_id, need_sz, tried);
                    }
                }
                if (alt_log_id >= 0) {
                    _fallback_log_cache_update(orig_log_id, alt_log_id, now_us);
                }
                if (alt_log_id < 0) {
                    break;
                }
                tried[alt_log_id] = true;
                if (_log_tiny_low_remaining((uint32_t)alt_log_id, sz)) {
                    continue;
                }

                it = log_reserve_item((uint32_t)alt_log_id, sz);
                if (it != NULL) {
                    *log_id = alt_log_id;
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_item_alloc_fallback_hit);
                    return it;
                }

                bool alt_gc_busy =
                    __atomic_load_n(&heap.mlogs[alt_log_id].gc_in_progress,
                                    __ATOMIC_RELAXED) != 0;
                if (!alt_gc_busy) {
                    _hint_front_gc_if_low_space(alt_log_id, sz);
                }
                if (!alt_gc_busy && mlog_heap_can_expand(sz) &&
                    log_expand_by_size((uint32_t)alt_log_id, sz)) {
                    it = log_reserve_item((uint32_t)alt_log_id, sz);
                    if (it != NULL) {
                        *log_id = alt_log_id;
                        g_alloc_fail_streak = 0;
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_item_alloc_fallback_hit);
                        return it;
                    }
                }
            }
    } else {
            bool can_expand_now = mlog_heap_can_expand(sz);
            size_t need_sz = can_expand_now ? 0 : sz;
            ENSURE_NOW_US();
            alt_log_id = _fallback_log_cache_pick(orig_log_id, need_sz, NULL, now_us);
            if (alt_log_id < 0) {
                if (fast_space_probe) {
                    alt_log_id = _find_first_fit_log_rr(
                        (uint32_t)orig_log_id, need_sz, NULL, 16u,
                        rr_seed);
                }
            }
            if (alt_log_id < 0) {
                alt_log_id = _find_max_remaining_log((uint32_t)orig_log_id, need_sz, NULL);
            }
            if (alt_log_id >= 0) {
                _fallback_log_cache_update(orig_log_id, alt_log_id, now_us);
            }
            if (alt_log_id >= 0) {
                if (_log_tiny_low_remaining((uint32_t)alt_log_id, sz)) {
                    alt_log_id = -1;
                }
            }
            if (alt_log_id >= 0) {
                it = log_reserve_item((uint32_t)alt_log_id, sz);
                if (it != NULL) {
                    *log_id = alt_log_id;
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_item_alloc_fallback_hit);
                    return it;
                }

                bool alt_gc_busy =
                    __atomic_load_n(&heap.mlogs[alt_log_id].gc_in_progress,
                                    __ATOMIC_RELAXED) != 0;
                if (!alt_gc_busy) {
                    _hint_front_gc_if_low_space(alt_log_id, sz);
                }
                if (!alt_gc_busy && mlog_heap_can_expand(sz) &&
                    log_expand_by_size((uint32_t)alt_log_id, sz)) {
                    it = log_reserve_item((uint32_t)alt_log_id, sz);
                    if (it != NULL) {
                        *log_id = alt_log_id;
                        g_alloc_fail_streak = 0;
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_item_alloc_fallback_hit);
                        return it;
                    }
                }
            }
    }

    /*
     * 4) Last front-path assist before failure:
     * try bounded selective compact on a tiny candidate set so reclaimed
     * bytes can be converted into immediate append capacity.
     */
    if (!mlog_heap_can_expand(sz)) {
        int32_t compact_log_id = -1;
        it = _try_fg_compact_candidates_for_insert(
            sz, orig_log_id, single_front_thread, &compact_log_id);
        if (it != NULL && compact_log_id >= 0) {
            *log_id = compact_log_id;
            g_alloc_fail_streak = 0;
            MLOG_ALLOC_INCR(item_alloc);
            return it;
        }
    }

    /* 5) Final failure path. */
    int32_t reclaim_log_id = _find_force_reclaim_log(orig_log_id, g_alloc_fail_streak);
    if (reclaim_log_id >= 0) {
        _reclaim_log_diag_note_pick((uint32_t)reclaim_log_id,
                                    g_last_reclaim_pick_reason);
    }

    proc_time_fine_i fail_now_us = _mono_us();
    uint32_t gc_req_streak = _alloc_fail_gc_req_streak_threshold();
    if (g_alloc_fail_streak >= gc_req_streak &&
        (fail_now_us - g_last_alloc_fail_gc_req_at_us) >= GC_FAIL_REQ_MIN_US) {
        g_last_alloc_fail_gc_req_at_us = fail_now_us;
        size_t orig_cap = _log_capacity_fast((uint32_t)orig_log_id);
        if (orig_cap > LOG_TINY_ALLOC_SKIP_CAP) {
            bool req_front = mlog_gc_backup_can_fit_quick((uint32_t)orig_log_id);
            if (!req_front && orig_cap >= ((size_t)2048 * (size_t)MiB)) {
                proc_time_fine_i sparse_req_min_us = 0;
                uint32_t sparse_live_pct_limit = 0;
                if (orig_cap >= ((size_t)3072 * (size_t)MiB)) {
                    sparse_req_min_us = (proc_time_fine_i)GC_FAIL_SPARSE_REQ_MIN_US;
                    sparse_live_pct_limit = GC_FAIL_SPARSE_REQ_XL_LIVE_PCT;
                } else {
                    sparse_req_min_us = (proc_time_fine_i)GC_FAIL_SPARSE_REQ_MID_MIN_US;
                    sparse_live_pct_limit = GC_FAIL_SPARSE_REQ_MID_LIVE_PCT;
                }
                if ((fail_now_us - g_last_alloc_fail_gc_sparse_req_at_us) >=
                    sparse_req_min_us) {
                    uint32_t woff = __atomic_load_n(
                        &heap.mlogs[orig_log_id].write_offset, __ATOMIC_RELAXED);
                    uint32_t live = __atomic_load_n(
                        &heap.mlogs[orig_log_id].live_bytes, __ATOMIC_RELAXED);
                    bool sparse = (woff >= (uint32_t)(512 * MiB)) &&
                                  (live < woff) &&
                                  ((uint64_t)live * 100ULL <=
                                   (uint64_t)woff * sparse_live_pct_limit);
                    if (sparse) {
                        g_last_alloc_fail_gc_sparse_req_at_us = fail_now_us;
                        req_front = true;
                    }
                }
            }
            if (req_front) {
                mlog_schedule_gc_front((uint32_t)orig_log_id);
            }
        }
        if (reclaim_log_id >= 0 && reclaim_log_id != orig_log_id) {
            if (_allow_reclaim_tail_gc((uint32_t)reclaim_log_id, fail_now_us)) {
                mlog_schedule_gc((uint32_t)reclaim_log_id);
                _reclaim_log_diag_note_tail_sched((uint32_t)reclaim_log_id);
            }
        }
    }

    bool emergency_small_heap_mode =
        !mlog_effective_no_gc_fast() &&
        heap.heap_size <= (size_t)(6ULL * GiB);
    uint32_t emergency_streak = _emergency_reclaim_fail_streak_threshold();
    if (emergency_small_heap_mode &&
        emergency_streak > 256u) {
        emergency_streak = 256u;
    }
    if (multi_front_thread &&
        heap.heap_size >= (size_t)(16ULL << 30) &&
        emergency_streak < 8192u) {
        emergency_streak = 8192u;
    }
    proc_time_fine_i emergency_req_min_us = (proc_time_fine_i)EMERGENCY_RECLAIM_REQ_MIN_US;
    if (emergency_small_heap_mode) {
        if (heap.heap_size <= (size_t)(1ULL * GiB)) {
            if (emergency_req_min_us > (proc_time_fine_i)5000) {
                emergency_req_min_us = (proc_time_fine_i)5000;
            }
        } else if (emergency_req_min_us < (proc_time_fine_i)30000) {
            emergency_req_min_us = (proc_time_fine_i)30000;
        }
    }
    if (multi_front_thread &&
        heap.heap_size >= (size_t)(16ULL << 30) &&
        emergency_req_min_us < (proc_time_fine_i)200000) {
        emergency_req_min_us = (proc_time_fine_i)200000;
    }
    if (single_front_thread &&
        heap.heap_size >= (size_t)(32ULL * GiB) &&
        emergency_req_min_us > (proc_time_fine_i)2000) {
        emergency_req_min_us = (proc_time_fine_i)2000;
    }
    if (reclaim_log_id >= 0 &&
        g_alloc_fail_streak >= emergency_streak &&
        (!emergency_small_heap_mode || !mlog_heap_can_expand(sz))) {
        if ((fail_now_us - g_last_emergency_reclaim_req_at_us) >=
            emergency_req_min_us) {
            int32_t emergency_log_id = reclaim_log_id;
            MLOG_OBS_INC(g_obs_emergency_attempt);
            g_last_emergency_reclaim_req_at_us = fail_now_us;
            _reclaim_log_diag_note_emergency_try((uint32_t)emergency_log_id);
            proc_time_i now = time_proc_sec();
            proc_time_i last_reclaim =
                __atomic_load_n(&heap.mlogs[emergency_log_id].last_emergency_gc_at,
                                __ATOMIC_RELAXED);
            proc_time_i emergency_log_min_interval =
                (proc_time_i)LOG_GC_EMERGENCY_MIN_INTERVAL;
            if (heap.heap_size <= (size_t)(1ULL * GiB) &&
                emergency_log_min_interval > 0) {
                emergency_log_min_interval = 0;
            }
            if ((now - last_reclaim) >= emergency_log_min_interval) {
                __atomic_store_n(&heap.mlogs[emergency_log_id].last_emergency_gc_at,
                                 now, __ATOMIC_RELAXED);
                bool allow_erase =
                    _allow_emergency_reclaim_erase((uint32_t)emergency_log_id,
                                                   g_alloc_fail_streak);
                bool tiny_pressure_wipe =
                    (heap.heap_size <= (size_t)(1ULL * GiB)) &&
                    !mlog_heap_can_expand(sz) &&
                    (g_alloc_fail_streak >= 512u);
                bool small_pressure_wipe =
                    (heap.heap_size > (size_t)(1ULL * GiB)) &&
                    (heap.heap_size <= (size_t)(6ULL * GiB)) &&
                    !mlog_heap_can_expand(sz) &&
                    (g_alloc_fail_streak >= 96u);
                if (tiny_pressure_wipe) {
                    allow_erase = true;
                }
                if (small_pressure_wipe) {
                    allow_erase = true;
                }
                if (heap.heap_size <= (size_t)(1ULL * GiB) &&
                    g_alloc_fail_streak < 32u) {
                    allow_erase = false;
                }
                uint32_t large_erase_min_streak = 48u;
                if (single_front_thread &&
                    heap.heap_size >= (size_t)(96ULL * GiB) &&
                    g_alloc_fail_streak < large_erase_min_streak) {
                    allow_erase = false;
                }
                size_t reclaim_cap = _log_capacity_fast((uint32_t)emergency_log_id);
                bool hot_reclaim_log = (emergency_log_id == orig_log_id);
                /*
                 * Avoid wiping the currently failing (hot) shard in foreground:
                 * this can amplify misses on active keys. Let GC handle it.
                 */
                if (hot_reclaim_log &&
                    !(heap.heap_size <= (size_t)(1ULL * GiB) &&
                      g_alloc_fail_streak >= 128u)) {
                    allow_erase = false;
                    _reclaim_log_diag_note_emergency_hot_skip(
                        (uint32_t)emergency_log_id);
                }
                bool tiny_severe_erase =
                    (heap.heap_size <= (size_t)(1ULL * GiB)) &&
                    (g_alloc_fail_streak >= 96u);
                bool small_severe_erase = small_pressure_wipe;
                if (allow_erase &&
                    g_alloc_fail_streak < EMERGENCY_RECLAIM_OVERRIDE_FAIL_STREAK &&
                    !tiny_severe_erase &&
                    !small_severe_erase) {
                    uint32_t reclaim_live_now = __atomic_load_n(
                        &heap.mlogs[emergency_log_id].live_bytes, __ATOMIC_RELAXED);
                    if (reclaim_cap <= (size_t)EMERGENCY_RECLAIM_SMALL_CAP_GUARD &&
                        reclaim_live_now >= (uint32_t)EMERGENCY_RECLAIM_SMALL_LIVE_GUARD) {
                        allow_erase = false;
                        _reclaim_log_diag_note_emergency_hot_skip(
                            (uint32_t)emergency_log_id);
                    }
                }
                uint32_t reclaim_write_before =
                    __atomic_load_n(&heap.mlogs[emergency_log_id].write_offset,
                                    __ATOMIC_RELAXED);
                uint32_t reclaim_live_before =
                    __atomic_load_n(&heap.mlogs[emergency_log_id].live_bytes,
                                    __ATOMIC_RELAXED);
                size_t reclaim_cap_now =
                    _log_capacity_fast((uint32_t)emergency_log_id);
                uint32_t reclaimable_before =
                    (reclaim_write_before > reclaim_live_before)
                        ? (reclaim_write_before - reclaim_live_before)
                        : 0u;
                uint32_t live_pct_before = 100u;
                if (reclaim_write_before > 0) {
                    live_pct_before =
                        (reclaim_live_before >= reclaim_write_before)
                            ? 100u
                            : (uint32_t)(((uint64_t)reclaim_live_before * 100ULL) /
                                         (uint64_t)reclaim_write_before);
                }
                uint32_t emergency_compact_min_write =
                    (uint32_t)EMERGENCY_COMPACT_MIN_WRITE;
                if (reclaim_cap_now <= (size_t)(64ULL * MiB)) {
                    uint32_t cap_based_min_write =
                        (uint32_t)(reclaim_cap_now * 3u / 4u);
                    if (cap_based_min_write < (2 * MiB)) {
                        cap_based_min_write = (2 * MiB);
                    }
                    if (emergency_compact_min_write > cap_based_min_write) {
                        emergency_compact_min_write = cap_based_min_write;
                    }
                } else if (heap.heap_size <= (size_t)(5ULL * GiB) &&
                           emergency_compact_min_write > (16 * MiB)) {
                    emergency_compact_min_write = (16 * MiB);
                }
                if (heap.heap_size <= (size_t)(1ULL * GiB) &&
                    emergency_compact_min_write > (4 * MiB)) {
                    emergency_compact_min_write = (4 * MiB);
                }
                size_t compact_need_reclaim = (size_t)EMERGENCY_COMPACT_MIN_RECLAIM;
                size_t need_x4 = (sz <= (SIZE_MAX >> 2)) ? (sz << 2) : SIZE_MAX;
                if (need_x4 > compact_need_reclaim) {
                    compact_need_reclaim = need_x4;
                }
                if (heap.heap_size <= (size_t)(1ULL * GiB) &&
                    compact_need_reclaim > (size_t)(4ULL * MiB)) {
                    compact_need_reclaim = (size_t)(4ULL * MiB);
                }
                uint32_t compact_live_pct_limit = EMERGENCY_COMPACT_MAX_LIVE_PCT;
                if (heap.heap_size <= (size_t)(1ULL * GiB)) {
                    compact_live_pct_limit = 70u;
                } else if (heap.heap_size <= (size_t)(6ULL * GiB)) {
                    compact_live_pct_limit = 60u;
                }
                bool allow_compact =
                    reclaim_write_before >= emergency_compact_min_write &&
                    (size_t)reclaimable_before >= compact_need_reclaim &&
                    live_pct_before <= compact_live_pct_limit &&
                    reclaim_cap_now > reclaim_write_before &&
                    (reclaim_cap_now - reclaim_write_before) < compact_need_reclaim;
                uint32_t selective_min_dead = (4 * MiB);
                if (reclaim_cap_now <= (size_t)(64ULL * MiB) &&
                    selective_min_dead > (512 * KiB)) {
                    selective_min_dead = (512 * KiB);
                }
                if (selective_min_dead > reclaimable_before) {
                    selective_min_dead = reclaimable_before;
                }
                uint32_t selective_emergency_streak =
                    SELECTIVE_COMPACT_EMERGENCY_MIN_FAIL_STREAK;
                if (heap.heap_size <= (size_t)(1ULL * GiB) &&
                    selective_emergency_streak > 24u) {
                    selective_emergency_streak = 24u;
                } else if (_selective_compact_heap_eligible() &&
                           selective_emergency_streak > 128u) {
                    selective_emergency_streak = 128u;
                }
                bool selective_heap_eligible =
                    _selective_compact_heap_eligible();
                bool allow_selective_compact =
                    !mlog_heap_can_expand(sz) &&
                    g_alloc_fail_streak >= selective_emergency_streak &&
                    selective_heap_eligible &&
                    reclaim_write_before >= emergency_compact_min_write &&
                    reclaimable_before >= selective_min_dead;
                if (allow_selective_compact &&
                    heap.n_log <= 64 &&
                    emergency_log_id >= 0 &&
                    emergency_log_id < 64) {
                    if (g_emergency_selective_cooldown_nlog != heap.n_log) {
                        cc_memset(g_emergency_selective_cooldown_until_us, 0,
                                  sizeof(g_emergency_selective_cooldown_until_us));
                        g_emergency_selective_cooldown_nlog = heap.n_log;
                    }
                    proc_time_fine_i selective_cd_until =
                        g_emergency_selective_cooldown_until_us[emergency_log_id];
                    if (selective_cd_until != 0 &&
                        fail_now_us < selective_cd_until) {
                        allow_selective_compact = false;
                    }
                }
                if (multi_front_thread &&
                    heap.heap_size >= (size_t)(16ULL << 30)) {
                    /*
                     * MT front path: avoid foreground compact/erase stalls and
                     * let background GC absorb pressure asynchronously.
                     */
                    allow_compact = false;
                    allow_selective_compact = false;
                    allow_erase = false;
                }
                /*
                 * For sparse logs with little headroom, preserve live data via
                 * quick in-place compaction before falling back to full wipe.
                 */
                if (allow_compact) {
                    MLOG_OBS_INC(g_obs_emergency_compact_attempt);
                    if (compact_all_item_on_log_quick((uint32_t)emergency_log_id,
                                                      EMERGENCY_RECLAIM_QUICK_WAIT_US)) {
                        it = log_reserve_item((uint32_t)emergency_log_id, sz);
                        if (it != NULL) {
                            _reclaim_log_diag_note_emergency_erase(
                                (uint32_t)emergency_log_id, true, reclaim_live_before,
                                reclaim_write_before);
                            *log_id = emergency_log_id;
                            g_alloc_fail_streak =
                                _alloc_fail_streak_after_pressure_success(sz);
                            MLOG_ALLOC_INCR(item_alloc);
                            MLOG_OBS_INC(g_obs_emergency_compact_hit);
                            return it;
                        }
                    }
                }
                if (allow_selective_compact) {
                    proc_time_fine_i selective_cooldown_us = (proc_time_fine_i)120000;
                    if (heap.heap_size <= (size_t)(6ULL * GiB) &&
                        selective_cooldown_us < (proc_time_fine_i)500000) {
                        selective_cooldown_us = (proc_time_fine_i)500000;
                    }
                    size_t selective_need = sz;
                    if (heap.heap_size <= (size_t)(1ULL * GiB)) {
                        if (selective_need <= (SIZE_MAX >> 3)) {
                            selective_need <<= 3;
                        } else {
                            selective_need = SIZE_MAX;
                        }
                        if (selective_need < (size_t)(512ULL * KiB)) {
                            selective_need = (size_t)(512ULL * KiB);
                        }
                        if (selective_need > (size_t)(4ULL * MiB)) {
                            selective_need = (size_t)(4ULL * MiB);
                        }
                    } else if (heap.heap_size <= (size_t)(6ULL * GiB)) {
                        if (selective_need <= (SIZE_MAX >> 2)) {
                            selective_need <<= 2;
                        } else {
                            selective_need = SIZE_MAX;
                        }
                        if (selective_need < (size_t)(256ULL * KiB)) {
                            selective_need = (size_t)(256ULL * KiB);
                        }
                        if (selective_need > (size_t)(2ULL * MiB)) {
                            selective_need = (size_t)(2ULL * MiB);
                        }
                    }
                    MLOG_OBS_INC(g_obs_emergency_selective_attempt);
                    if (compact_item_on_log_for_insert_quick(
                            (uint32_t)emergency_log_id, selective_need,
                            EMERGENCY_RECLAIM_QUICK_WAIT_US, true)) {
                        it = log_reserve_item((uint32_t)emergency_log_id, sz);
                        if (it != NULL) {
                            if (heap.n_log <= 64 &&
                                emergency_log_id >= 0 &&
                                emergency_log_id < 64) {
                                g_emergency_selective_cooldown_until_us[emergency_log_id] =
                                    fail_now_us + selective_cooldown_us;
                            }
                            *log_id = emergency_log_id;
                            g_alloc_fail_streak =
                                _alloc_fail_streak_after_pressure_success(sz);
                            MLOG_ALLOC_INCR(item_alloc);
                            MLOG_OBS_INC(g_obs_emergency_selective_hit);
                            return it;
                        }
                    }
                    if (heap.n_log <= 64 &&
                        emergency_log_id >= 0 &&
                        emergency_log_id < 64) {
                        g_emergency_selective_cooldown_until_us[emergency_log_id] =
                            fail_now_us + selective_cooldown_us;
                    }
                }
                if (!allow_erase) {
                    size_t emergency_cap =
                        _log_capacity_fast((uint32_t)emergency_log_id);
                    bool issue_tail_sched = true;
                    /*
                     * For large logs, front-GC requests can self-amplify under
                     * pred-abort pressure; tail scheduling is enough to keep
                     * progress without triggering front storm loops.
                     */
                    if (emergency_cap < FORCE_RECLAIM_SPARSE_MIN_CAP) {
                        mlog_schedule_gc_front((uint32_t)emergency_log_id);
                        _reclaim_log_diag_note_emergency_sched_front(
                            (uint32_t)emergency_log_id);
                    } else if (heap.n_log <= 64 &&
                               emergency_log_id >= 0 &&
                               emergency_log_id < 64) {
                        proc_time_fine_i avoid_us =
                            _emergency_large_noerase_avoid_us(g_alloc_fail_streak);
                        proc_time_fine_i tail_cooldown_us =
                            _emergency_large_noerase_tail_cooldown_us(
                                g_alloc_fail_streak);
                        if (g_reclaim_avoid_nlog != heap.n_log) {
                            cc_memset(g_reclaim_avoid_until_us, 0,
                                      sizeof(g_reclaim_avoid_until_us));
                            g_reclaim_avoid_nlog = heap.n_log;
                        }
                        g_reclaim_avoid_until_us[emergency_log_id] =
                            fail_now_us + avoid_us;
                        if (g_large_noerase_tail_nlog != heap.n_log) {
                            cc_memset(g_large_noerase_tail_until_us, 0,
                                      sizeof(g_large_noerase_tail_until_us));
                            g_large_noerase_tail_nlog = heap.n_log;
                        }
                        if (fail_now_us <
                            g_large_noerase_tail_until_us[emergency_log_id]) {
                            issue_tail_sched = false;
                        } else {
                            g_large_noerase_tail_until_us[emergency_log_id] =
                                fail_now_us + tail_cooldown_us;
                        }
                    }
                    if (issue_tail_sched) {
                        mlog_schedule_gc((uint32_t)emergency_log_id);
                        _reclaim_log_diag_note_emergency_sched_tail(
                            (uint32_t)emergency_log_id);
                    }
                    goto emergency_reclaim_done;
                }

                uint32_t wipe_write_before =
                    __atomic_load_n(&heap.mlogs[emergency_log_id].write_offset,
                                    __ATOMIC_RELAXED);
                uint32_t wipe_live_before =
                    __atomic_load_n(&heap.mlogs[emergency_log_id].live_bytes,
                                    __ATOMIC_RELAXED);
                MLOG_OBS_INC(g_obs_emergency_erase_attempt);
                bool erased = false;
                if (small_pressure_wipe) {
                    erased = erase_all_item_on_log((uint32_t)emergency_log_id);
                } else {
                    erased = erase_all_item_on_log_quick(
                        (uint32_t)emergency_log_id, EMERGENCY_RECLAIM_QUICK_WAIT_US);
                }
                if (erased) {
                    _reclaim_log_diag_note_emergency_erase(
                        (uint32_t)emergency_log_id, true, wipe_live_before,
                        wipe_write_before);
                    it = log_reserve_item((uint32_t)emergency_log_id, sz);
                    if (it != NULL) {
                        *log_id = emergency_log_id;
                        g_alloc_fail_streak =
                            _alloc_fail_streak_after_pressure_success(sz);
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_emergency_erase_hit);
                        return it;
                    }
                } else {
                    _reclaim_log_diag_note_emergency_erase(
                        (uint32_t)emergency_log_id, false, 0, 0);
                }
                mlog_schedule_gc_front((uint32_t)emergency_log_id);
                _reclaim_log_diag_note_emergency_sched_front(
                    (uint32_t)emergency_log_id);
                mlog_schedule_gc((uint32_t)emergency_log_id);
                _reclaim_log_diag_note_emergency_sched_tail(
                    (uint32_t)emergency_log_id);
            }
        }
    }
emergency_reclaim_done:
    /*
     * Last-chance bounded selective compact:
     * when all regular paths fail, periodically compact the selected reclaim
     * log with TTL-aware victim picking so we can convert repeated ENOMEM
     * into progress under sustained pressure.
     */
    if (reclaim_log_id >= 0 &&
        reclaim_log_id < (int32_t)heap.n_log &&
        heap.n_log <= 64 &&
        !mlog_effective_no_gc_fast() &&
        (single_front_thread ||
         heap.heap_size < (size_t)(16ULL << 30))) {
        uint32_t lastchance_min_fail_streak = 128u;
        if (heap.heap_size <= (size_t)(1ULL * GiB)) {
            lastchance_min_fail_streak = 48u;
        } else if (heap.heap_size <= (size_t)(6ULL * GiB)) {
            lastchance_min_fail_streak = 96u;
        } else if (heap.heap_size >= (size_t)(16ULL * GiB)) {
            lastchance_min_fail_streak = 256u;
        }
        if (g_alloc_fail_streak < lastchance_min_fail_streak) {
            goto skip_lastchance_compact;
        }

        uint32_t reclaim_u = (uint32_t)reclaim_log_id;
        size_t reclaim_cap = _log_capacity_fast(reclaim_u);
        if (reclaim_cap == 0) {
            goto skip_lastchance_compact;
        }
        uint32_t reclaim_write_before =
            __atomic_load_n(&heap.mlogs[reclaim_u].write_offset, __ATOMIC_RELAXED);
        uint32_t reclaim_live_before =
            __atomic_load_n(&heap.mlogs[reclaim_u].live_bytes, __ATOMIC_RELAXED);
        uint32_t reclaim_dead_before =
            (reclaim_write_before > reclaim_live_before)
                ? (reclaim_write_before - reclaim_live_before)
                : 0u;
        size_t reclaim_remaining_before =
            (reclaim_write_before >= reclaim_cap) ? 0 : (reclaim_cap - reclaim_write_before);

        if (reclaim_remaining_before >= sz) {
            goto skip_lastchance_compact;
        }

        uint32_t min_write = (uint32_t)(reclaim_cap / 8u);
        if (min_write < (8 * MiB)) {
            min_write = (8 * MiB);
        }
        if (reclaim_write_before < min_write) {
            goto skip_lastchance_compact;
        }

        uint32_t min_dead = (uint32_t)(reclaim_cap / 64u);
        if (min_dead < (256 * KiB)) {
            min_dead = (256 * KiB);
        } else if (min_dead > (8 * MiB)) {
            min_dead = (8 * MiB);
        }
        uint32_t need_dead = (sz > (size_t)(UINT32_MAX >> 1))
                                 ? UINT32_MAX
                                 : (uint32_t)(sz << 1);
        if (min_dead < need_dead) {
            min_dead = need_dead;
        }
        /*
         * Last-chance selective compact scans the whole log. When dead bytes are
         * too small and live bytes are still large, this path is usually
         * high-cost and low-yield during startup.
         */
        if (reclaim_dead_before < min_dead &&
            reclaim_live_before > (8 * MiB)) {
            goto skip_lastchance_compact;
        }

        if (g_nogc_compact_nlog != heap.n_log) {
            cc_memset(g_nogc_compact_cooldown_until_us, 0,
                      sizeof(g_nogc_compact_cooldown_until_us));
            g_nogc_compact_nlog = heap.n_log;
        }
        ENSURE_NOW_US();
        proc_time_fine_i lastchance_cooldown_until =
            g_nogc_compact_cooldown_until_us[reclaim_log_id];
        if (lastchance_cooldown_until == 0 ||
            now_us >= lastchance_cooldown_until) {
            g_nogc_compact_cooldown_until_us[reclaim_log_id] =
                now_us + (proc_time_fine_i)100000;
            if (compact_item_on_log_for_insert_quick(
                    (uint32_t)reclaim_log_id, sz,
                    EMERGENCY_RECLAIM_QUICK_WAIT_US, true)) {
                it = log_reserve_item((uint32_t)reclaim_log_id, sz);
                if (it != NULL) {
                    *log_id = reclaim_log_id;
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_emergency_selective_hit);
                    return it;
                }
            }
        }
    }
skip_lastchance_compact:

    if (g_alloc_fail_streak < UINT32_MAX) {
        g_alloc_fail_streak++;
    }
    MLOG_OBS_INC(g_obs_item_alloc_final_fail);
    MLOG_ALLOC_INCR(item_alloc_ex);
    MLOG_DEBUG_INC(g_debug_item_alloc_fail);
    uint64_t emit = ++g_item_alloc_fail_log_emit;
    if ((emit & ((1u << 16) - 1u)) == 1u) {
        log_warn("item allocation failed in log %u (suppressed=%" PRIu64 ")",
                 (uint32_t)orig_log_id, emit - 1);
    }
#undef ENSURE_NOW_US
    return NULL;
}

static bool
_try_ttl_pressure_reclaim_for_new_insert(const struct bstring *key, size_t sz,
                                         int32_t *log_id, struct item **it_out,
                                         bool postfail_override)
{
    if (key == NULL || key->data == NULL || key->len == 0 ||
        log_id == NULL || it_out == NULL) {
        return false;
    }
    uint64_t key_hash64 = _key_hash64(key);
    bool multi_front = !_single_front_thread_mode();
    uint32_t pressure_reclaim_fail_streak = TTL_PRESSURE_RECLAIM_MIN_FAIL_STREAK;
    if (heap.heap_size <= TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX &&
        pressure_reclaim_fail_streak > TTL_PRESSURE_RECLAIM_TINY_MIN_FAIL_STREAK) {
        pressure_reclaim_fail_streak = TTL_PRESSURE_RECLAIM_TINY_MIN_FAIL_STREAK;
    }
    if (postfail_override &&
        heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX &&
        pressure_reclaim_fail_streak > TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK) {
        pressure_reclaim_fail_streak =
            TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK;
    }
    if (heap.heap_size >= (size_t)(8ULL << 30) &&
        pressure_reclaim_fail_streak > 64u) {
        /*
         * On medium/large heaps, waiting too long before TTL-pressure reclaim
         * can let set-miss amplification build up over long traces.
         */
        pressure_reclaim_fail_streak = 64u;
    } else if (heap.heap_size >= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MIN &&
               heap.heap_size <= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MAX &&
               pressure_reclaim_fail_streak >
                   TTL_PRESSURE_RECLAIM_MEDIUM_MIN_FAIL_STREAK) {
        pressure_reclaim_fail_streak =
            TTL_PRESSURE_RECLAIM_MEDIUM_MIN_FAIL_STREAK;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(32ULL << 30) &&
            pressure_reclaim_fail_streak > 20u) {
            pressure_reclaim_fail_streak = 20u;
        } else if (heap.heap_size >= (size_t)(16ULL << 30) &&
                   pressure_reclaim_fail_streak > 24u) {
            pressure_reclaim_fail_streak = 24u;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   pressure_reclaim_fail_streak > 28u) {
            pressure_reclaim_fail_streak = 28u;
        }
    }
    if (multi_front &&
        pressure_reclaim_fail_streak > TTL_PRESSURE_MT_MIN_FAIL_STREAK) {
        pressure_reclaim_fail_streak = TTL_PRESSURE_MT_MIN_FAIL_STREAK;
    }
    if (g_alloc_fail_streak < pressure_reclaim_fail_streak) {
        return false;
    }
    bool heap_expandable = mlog_heap_can_expand(sz);
    bool allow_postfail_expand_bypass =
        postfail_override &&
        heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX;
    bool allow_mt_expand_bypass = false;
    if (heap_expandable &&
        !allow_postfail_expand_bypass &&
        multi_front &&
        g_alloc_fail_streak >= pressure_reclaim_fail_streak &&
        *log_id >= 0 &&
        (uint32_t)*log_id < heap.n_log) {
        uint32_t lid = (uint32_t)*log_id;
        if (_log_unreclaimable_low_space(lid, sz) ||
            _log_tiny_low_remaining(lid, sz)) {
            allow_mt_expand_bypass = true;
        }
    }
    if (heap_expandable &&
        !allow_postfail_expand_bypass &&
        multi_front &&
        heap.heap_size >= (size_t)(16ULL << 30) &&
        g_alloc_fail_streak >= 32u) {
        /*
         * On large MT heaps, allowing occasional TTL reclaim even before
         * expansion is fully exhausted reduces prolonged set-fail streaks.
         */
        allow_mt_expand_bypass = true;
    }
    if (heap_expandable &&
        !allow_postfail_expand_bypass &&
        !allow_mt_expand_bypass) {
        MLOG_OBS_INC(g_obs_ttl_reclaim_skip_expand);
        return false;
    }
    if (heap.heap_size >= (size_t)(48ULL * GiB) &&
        g_alloc_fail_streak < TTL_PRESSURE_RECLAIM_LARGE_HEAP_MIN_FAIL_STREAK_EFF) {
        return false;
    }

    proc_time_fine_i now_us = _mono_us();
    proc_time_fine_i fail_cooldown_us =
        (proc_time_fine_i)TTL_PRESSURE_RECLAIM_FAIL_COOLDOWN_US;
    if (heap.heap_size >= (size_t)(16ULL << 30) &&
        fail_cooldown_us > (proc_time_fine_i)80000) {
        fail_cooldown_us = (proc_time_fine_i)80000;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            fail_cooldown_us > (proc_time_fine_i)70000) {
            fail_cooldown_us = (proc_time_fine_i)70000;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   fail_cooldown_us > (proc_time_fine_i)90000) {
            fail_cooldown_us = (proc_time_fine_i)90000;
        }
    }
    proc_time_fine_i postfail_min_us = (proc_time_fine_i)TTL_POSTFAIL_RECLAIM_MIN_US;
    if (heap.heap_size >= (size_t)(16ULL << 30) &&
        postfail_min_us > (proc_time_fine_i)60000) {
        postfail_min_us = (proc_time_fine_i)60000;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            postfail_min_us > (proc_time_fine_i)45000) {
            postfail_min_us = (proc_time_fine_i)45000;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   postfail_min_us > (proc_time_fine_i)60000) {
            postfail_min_us = (proc_time_fine_i)60000;
        }
    }
    if (!postfail_override) {
        if (g_last_ttl_pressure_reclaim_fail_at_us != 0 &&
            (now_us - g_last_ttl_pressure_reclaim_fail_at_us) <
                fail_cooldown_us) {
            return false;
        }
    } else if ((now_us - g_last_ttl_postfail_reclaim_at_us) < postfail_min_us) {
        return false;
    }

    proc_time_fine_i min_interval_us = (proc_time_fine_i)TTL_PRESSURE_RECLAIM_MIN_US;
    if (heap.heap_size <= TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX &&
        min_interval_us > (proc_time_fine_i)TTL_PRESSURE_RECLAIM_TINY_MIN_US) {
        min_interval_us = (proc_time_fine_i)TTL_PRESSURE_RECLAIM_TINY_MIN_US;
    } else if (heap.heap_size >= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MIN &&
               heap.heap_size <= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MAX &&
               min_interval_us >
                   (proc_time_fine_i)TTL_PRESSURE_RECLAIM_MEDIUM_MIN_US) {
        min_interval_us = (proc_time_fine_i)TTL_PRESSURE_RECLAIM_MEDIUM_MIN_US;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL << 30) &&
            min_interval_us > (proc_time_fine_i)70000) {
            min_interval_us = (proc_time_fine_i)70000;
        } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                   min_interval_us > (proc_time_fine_i)80000) {
            min_interval_us = (proc_time_fine_i)80000;
        }
    }
    if (!postfail_override) {
        if ((now_us - g_last_ttl_pressure_reclaim_try_at_us) < min_interval_us) {
            return false;
        }
        if (!_mt_ttl_reclaim_gate_acquire(now_us, min_interval_us)) {
            return false;
        }
        g_last_ttl_pressure_reclaim_try_at_us = now_us;
    } else {
        if (!_mt_ttl_reclaim_gate_acquire(now_us, postfail_min_us)) {
            return false;
        }
        g_last_ttl_postfail_reclaim_at_us = now_us;
    }
    MLOG_OBS_INC(g_obs_ttl_reclaim_attempt);
    if (postfail_override) {
        MLOG_OBS_INC(g_obs_ttl_reclaim_postfail_attempt);
    }

    struct item *oit = item_get(key, NULL);
    if (oit != NULL) {
        item_release(oit);
        return false;
    }

    size_t target_reclaim = (sz <= (SIZE_MAX >> 1)) ? (sz << 1) : SIZE_MAX;
    size_t reclaim_floor = (size_t)(384ULL * KiB);
    if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX) {
        reclaim_floor = (size_t)(256ULL * KiB);
    } else if (heap.heap_size >= (size_t)(16ULL * GiB)) {
        reclaim_floor = (size_t)(1ULL * MiB);
    } else if (heap.heap_size >= (size_t)(8ULL * GiB)) {
        reclaim_floor = (size_t)(768ULL * KiB);
    } else if (heap.heap_size >= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MIN &&
               heap.heap_size <= TTL_PRESSURE_RECLAIM_MEDIUM_HEAP_MAX) {
        reclaim_floor = (size_t)(640ULL * KiB);
    } else if (heap.heap_size >= (size_t)(4ULL * GiB)) {
        reclaim_floor = (size_t)(512ULL * KiB);
    }
    if (target_reclaim < reclaim_floor) {
        target_reclaim = reclaim_floor;
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(16ULL * GiB) &&
            target_reclaim < (size_t)(2ULL * MiB)) {
            target_reclaim = (size_t)(2ULL * MiB);
        }
        if (g_alloc_fail_streak >= 128u &&
            target_reclaim < (size_t)(4ULL * MiB)) {
            target_reclaim = (size_t)(4ULL * MiB);
        }
    }
    size_t target_reclaim_cap = (size_t)(8ULL * MiB);
    if (heap.heap_size >= (size_t)(96ULL * GiB)) {
        target_reclaim_cap = (size_t)(24ULL * MiB);
    } else if (heap.heap_size >= (size_t)(32ULL * GiB)) {
        target_reclaim_cap = (size_t)(16ULL * MiB);
    }
    if (!multi_front) {
        if (heap.heap_size >= (size_t)(96ULL * GiB) &&
            target_reclaim_cap < (size_t)(48ULL * MiB)) {
            target_reclaim_cap = (size_t)(48ULL * MiB);
        } else if (heap.heap_size >= (size_t)(32ULL * GiB) &&
                   target_reclaim_cap < (size_t)(32ULL * MiB)) {
            target_reclaim_cap = (size_t)(32ULL * MiB);
        } else if (heap.heap_size >= (size_t)(16ULL * GiB) &&
                   target_reclaim_cap < (size_t)(24ULL * MiB)) {
            target_reclaim_cap = (size_t)(24ULL * MiB);
        }
        if (g_alloc_fail_streak >= 256u &&
            target_reclaim_cap < (size_t)(48ULL * MiB)) {
            target_reclaim_cap = (size_t)(48ULL * MiB);
        }
    }
    if (multi_front && heap.heap_size >= (size_t)(16ULL * GiB)) {
        uint32_t n_thread = _front_n_thread();
        size_t mt_min_reclaim = (size_t)(4ULL * MiB);
        if (n_thread >= 8u) {
            mt_min_reclaim = (size_t)(6ULL * MiB);
        }
        if (heap.heap_size >= (size_t)(48ULL * GiB) &&
            mt_min_reclaim < (size_t)(8ULL * MiB)) {
            mt_min_reclaim = (size_t)(8ULL * MiB);
        }
        if (target_reclaim < mt_min_reclaim) {
            target_reclaim = mt_min_reclaim;
        }

        size_t mt_cap = (heap.heap_size >= (size_t)(96ULL * GiB))
                            ? (size_t)(40ULL * MiB)
                            : (size_t)(32ULL * MiB);
        if (target_reclaim_cap < mt_cap) {
            target_reclaim_cap = mt_cap;
        }
    }
    if (target_reclaim > target_reclaim_cap) {
        target_reclaim = target_reclaim_cap;
    }

    MLOG_DEBUG_INC(g_debug_ttl_reclaim_calls);
    size_t reclaimed = hashtable_reclaim_ttl_pressure(target_reclaim);
    if (multi_front && heap.heap_size >= (size_t)(16ULL * GiB)) {
        size_t bulk_floor = target_reclaim >> 1;
        if (bulk_floor < (size_t)(2ULL * MiB)) {
            bulk_floor = (size_t)(2ULL * MiB);
        }
        if (_front_n_thread() >= 8u && bulk_floor < (size_t)(4ULL * MiB)) {
            bulk_floor = (size_t)(4ULL * MiB);
        }
        if (reclaimed < bulk_floor) {
            size_t bulk_need = bulk_floor - reclaimed;
            size_t bulk_cap = (heap.heap_size >= (size_t)(96ULL * GiB))
                                  ? (size_t)(24ULL * MiB)
                                  : (size_t)(16ULL * MiB);
            if (bulk_need > bulk_cap) {
                bulk_need = bulk_cap;
            }
            MLOG_DEBUG_INC(g_debug_ttl_reclaim_force_calls);
            reclaimed += hashtable_reclaim_ttl_pressure_force(bulk_need);
        }
    }
    if (reclaimed < sz) {
        uint32_t force_fail_streak = TTL_PRESSURE_FORCE_RECLAIM_MIN_FAIL_STREAK;
        if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX) {
            force_fail_streak = TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK;
            if (force_fail_streak > 24u) {
                force_fail_streak = 24u;
            }
        } else if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX) {
            force_fail_streak = TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MIN_FAIL_STREAK;
            if (heap.heap_size <= (size_t)(2ULL << 30) &&
                force_fail_streak > 64u) {
                force_fail_streak = 64u;
            }
        }
        if (!multi_front) {
            if (heap.heap_size >= (size_t)(32ULL << 30) &&
                force_fail_streak > 64u) {
                force_fail_streak = 64u;
            } else if (heap.heap_size > TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                       force_fail_streak > 96u) {
                force_fail_streak = 96u;
            }
        }
        bool allow_force_reclaim =
            (heap.heap_size >= TTL_PRESSURE_FORCE_RECLAIM_MIN_HEAP) &&
            (g_alloc_fail_streak >= force_fail_streak);
        if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX &&
            !postfail_override &&
            g_alloc_fail_streak < 24u) {
            allow_force_reclaim = false;
        }
        if (allow_force_reclaim) {
            size_t force_need = sz - reclaimed;
            size_t min_force = (size_t)TTL_PRESSURE_FORCE_RECLAIM_MIN_BYTES_LARGE;
            if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_TINY_HEAP_MAX) {
                min_force = (size_t)TTL_PRESSURE_FORCE_RECLAIM_MIN_BYTES_TINY;
            } else if (heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX) {
                min_force = (size_t)TTL_PRESSURE_FORCE_RECLAIM_MIN_BYTES_SMALL;
            }
            if (heap.heap_size <= (size_t)(2ULL << 30) &&
                min_force > (size_t)(512ULL * KiB)) {
                min_force = (size_t)(512ULL * KiB);
            }
            if (force_need < min_force) {
                force_need = min_force;
            }
            size_t max_force = (size_t)TTL_PRESSURE_FORCE_RECLAIM_MAX_BYTES;
            if (heap.heap_size >= (size_t)(96ULL * GiB) &&
                max_force < (size_t)(24ULL * MiB)) {
                max_force = (size_t)(24ULL * MiB);
            } else if (heap.heap_size >= (size_t)(32ULL * GiB) &&
                       max_force < (size_t)(16ULL * MiB)) {
                max_force = (size_t)(16ULL * MiB);
            }
            if (!multi_front) {
                if (heap.heap_size >= (size_t)(96ULL * GiB) &&
                    max_force < (size_t)(48ULL * MiB)) {
                    max_force = (size_t)(48ULL * MiB);
                } else if (heap.heap_size >= (size_t)(32ULL * GiB) &&
                           max_force < (size_t)(32ULL * MiB)) {
                    max_force = (size_t)(32ULL * MiB);
                } else if (heap.heap_size >= (size_t)(16ULL * GiB) &&
                           max_force < (size_t)(24ULL * MiB)) {
                    max_force = (size_t)(24ULL * MiB);
                }
            }
            if (force_need > max_force) {
                force_need = max_force;
            }
            MLOG_DEBUG_INC(g_debug_ttl_reclaim_force_calls);
            reclaimed += hashtable_reclaim_ttl_pressure_force(force_need);
        }
    }
    MLOG_DEBUG_ADD(g_debug_ttl_reclaimed_bytes, (uint64_t)reclaimed);
    MLOG_OBS_ADD(g_obs_ttl_reclaim_bytes, (uint64_t)reclaimed);
    if (reclaimed < sz) {
        MLOG_OBS_INC(g_obs_ttl_reclaim_not_enough);
        g_last_ttl_pressure_reclaim_fail_at_us = now_us;
        return false;
    }
    g_last_ttl_pressure_reclaim_fail_at_us = 0;

    /*
     * Reclaimed entries become dead bytes; they are not directly appendable.
     * On large non-expandable heaps, run a bounded per-log selective compact
     * with cooldown so reclaim can convert into immediate alloc success.
     */
    if (!mlog_heap_can_expand(sz) &&
        heap.heap_size >= (size_t)(8ULL << 30) &&
        heap.n_log > 0 &&
        heap.n_log <= 64) {
        if (g_ttl_reclaim_compact_nlog != heap.n_log) {
            cc_memset(g_ttl_reclaim_compact_cooldown_until_us, 0,
                      sizeof(g_ttl_reclaim_compact_cooldown_until_us));
            g_ttl_reclaim_compact_nlog = heap.n_log;
        }

        int32_t compact_logs[4];
        uint32_t compact_n = 0;
#define PUSH_COMPACT_LOG(_id)                                                  \
        do {                                                                   \
            int32_t _cand = (_id);                                             \
            if (_cand >= 0 && _cand < (int32_t)heap.n_log) {                  \
                bool _dup = false;                                             \
                for (uint32_t _i = 0; _i < compact_n; _i++) {                 \
                    if (compact_logs[_i] == _cand) {                           \
                        _dup = true;                                           \
                        break;                                                 \
                    }                                                          \
                }                                                              \
                if (!_dup && compact_n < 4u) {                                 \
                    compact_logs[compact_n++] = _cand;                         \
                }                                                              \
            }                                                                  \
        } while (0)

        PUSH_COMPACT_LOG(*log_id);
        PUSH_COMPACT_LOG(_find_force_reclaim_log(*log_id, g_alloc_fail_streak));
        PUSH_COMPACT_LOG(_find_best_dead_reclaim_log((uint32_t)*log_id, sz, NULL));
        PUSH_COMPACT_LOG(_find_max_remaining_log((uint32_t)*log_id, sz, NULL));

#undef PUSH_COMPACT_LOG

        if (compact_n == 0) {
            MLOG_OBS_INC(g_obs_ttl_reclaim_compact_pick_empty);
        }

        for (uint32_t ci = 0; ci < compact_n; ci++) {
            int32_t compact_log_id = compact_logs[ci];
            if (compact_log_id < 0 || compact_log_id >= (int32_t)heap.n_log) {
                continue;
            }
            if (heap.mlogs[compact_log_id].accessible == 0) {
                continue;
            }
            if (__atomic_load_n(&heap.mlogs[compact_log_id].gc_in_progress,
                                __ATOMIC_RELAXED) != 0) {
                continue;
            }

            proc_time_fine_i compact_now_us = _mono_us();
            proc_time_fine_i cooldown_until =
                g_ttl_reclaim_compact_cooldown_until_us[compact_log_id];
            if (cooldown_until != 0 && compact_now_us < cooldown_until) {
                MLOG_OBS_INC(g_obs_ttl_reclaim_compact_cooldown_skip);
                continue;
            }

            struct item *fast_it = log_reserve_item((uint32_t)compact_log_id, sz);
            if (fast_it != NULL) {
                *log_id = compact_log_id;
                *it_out = fast_it;
                MLOG_OBS_INC(g_obs_ttl_reclaim_direct_reserve_hit);
                MLOG_OBS_INC(g_obs_ttl_reclaim_hit);
                if (postfail_override) {
                    MLOG_OBS_INC(g_obs_ttl_reclaim_postfail_hit);
                }
                return true;
            }

            uint32_t wait_us = NOGC_COMPACT_WAIT_US;
            if (heap.heap_size >= (size_t)(32ULL << 30)) {
                wait_us = EMERGENCY_RECLAIM_QUICK_WAIT_US;
            }
            MLOG_OBS_INC(g_obs_ttl_reclaim_compact_attempt);
            if (compact_item_on_log_for_insert_quick((uint32_t)compact_log_id,
                                                     sz, wait_us, true)) {
                MLOG_OBS_INC(g_obs_ttl_reclaim_compact_success);
                fast_it = log_reserve_item((uint32_t)compact_log_id, sz);
                if (fast_it != NULL) {
                    *log_id = compact_log_id;
                    *it_out = fast_it;
                    MLOG_OBS_INC(g_obs_ttl_reclaim_compact_hit);
                    MLOG_OBS_INC(g_obs_ttl_reclaim_hit);
                    if (postfail_override) {
                        MLOG_OBS_INC(g_obs_ttl_reclaim_postfail_hit);
                    }
                    return true;
                }
                MLOG_OBS_INC(g_obs_ttl_reclaim_compact_reserve_fail);
            }

            g_ttl_reclaim_compact_cooldown_until_us[compact_log_id] =
                compact_now_us + (proc_time_fine_i)TTL_RECLAIM_COMPACT_COOLDOWN_US;
        }
    }

    struct item *it = _item_alloc(sz, log_id, false, key_hash64);
    if (it == NULL) {
        g_last_ttl_pressure_reclaim_fail_at_us = now_us;
        return false;
    }
    MLOG_OBS_INC(g_obs_ttl_reclaim_hit);
    if (postfail_override) {
        MLOG_OBS_INC(g_obs_ttl_reclaim_postfail_hit);
    }
    *it_out = it;
    return true;
}

void
item_insert(struct item *it)
{
    if (it == NULL) {
        return;
    }
    uint32_t log_id = it->log_id;
    if (log_id >= heap.n_log) {
        log_warn("item insert failed: invalid log id");
        return;
    }
    if (g_last_reserved_inplace_update != 0 &&
        g_last_reserved_item == it) {
        g_last_reserved_inplace_update = 0;
        g_last_reserved_item = NULL;
        MLOG_DEBUG_INC(g_debug_item_insert_ok);
        MLOG_OBS_INC(g_obs_insert_ok);
        _log_wref_dec(&heap.mlogs[log_id]);
        return;
    }
    uint8_t *ptr = (uint8_t *)it;
    uint8_t *base = heap.mlogs[log_id].base;
    uint32_t offset = (uint32_t)(ptr - base);

    /*
     * Keep heap read lock around hashtable_put while GC can relocate items.
     */
    bool need_heap_lock = !hashtable_lock_free_mode();
    bool inserted = false;
    bool use_cached_hv = (g_last_reserved_item == it);
    uint64_t put_hv = g_last_reserved_hv;
    if (need_heap_lock) {
        mlog_heap_rdlock();
    }
    if (use_cached_hv) {
        inserted = hashtable_put_prehashed(it, (uint64_t)log_id,
                                           (uint64_t)offset, put_hv);
    } else {
        inserted = hashtable_put(it, (uint64_t)log_id, (uint64_t)offset);
    }
    if (need_heap_lock) {
        mlog_heap_rdunlock();
    }
    if (use_cached_hv) {
        g_last_reserved_item = NULL;
    }

    if (inserted) {
        MLOG_DEBUG_INC(g_debug_item_insert_ok);
        MLOG_OBS_INC(g_obs_insert_ok);
        /*
         * Learned index update is advisory for GC acceleration; run it outside
         * heap lock to keep set critical section short.
         */
        if (_li_should_record(log_id, it->expiration_time)) {
            item_li_set_tracked(it, learnedindex_record_insert(
                log_id, offset, it->expiration_time));
        }
    } else {
        MLOG_DEBUG_INC(g_debug_item_insert_fail);
        MLOG_OBS_INC(g_obs_insert_fail);
        size_t sz = item_size(it->klen, it->vlen, it->olen);
        it->deleted = 1;
        mlog_log_account_delete(&heap.mlogs[log_id], (uint32_t)sz);
    }

    _log_rref_dec(&heap.mlogs[log_id]);

}

struct item *
item_get(const struct bstring *key, uint64_t *cas)
{
    struct item *it;
    uint32_t log_id;
    uint64_t hv = _key_hash64_get_cached(key);
    uint8_t mode = _item_get_mode();
    bool lock_free = (mode & ITEM_GET_MODE_LOCK_FREE_BIT) != 0u;
    bool no_gc_fast = (mode & ITEM_GET_MODE_NO_GC_FAST_BIT) != 0u;
    bool fast_guard_mode =
        lock_free && !no_gc_fast &&
        ((mode & ITEM_GET_MODE_FAST_GUARD_BIT) != 0u);
    bool using_fast_guard = false;
    bool li_delete = false;
    uint32_t li_log_id = 0;
    uint32_t li_offset = 0;
    uint32_t li_exp = 0;

    if (lock_free) {
        if (fast_guard_mode) {
            mlog_fast_reader_guard_enter();
            using_fast_guard = true;
            it = hashtable_get_guarded_prehashed_fast(key->data, key->len, hv,
                                                      &log_id, cas);
        } else {
            it = no_gc_fast ?
                hashtable_get_prehashed(key->data, key->len, hv, &log_id, cas) :
                hashtable_get_ref_prehashed(key->data, key->len, hv, &log_id, cas);
        }
        if (it == NULL) {
            if (using_fast_guard) {
                mlog_fast_reader_guard_leave();
            }
            MLOG_HOT_INCR(mlog_get_miss_hash);
            return NULL;
        }
        if (log_id >= heap.n_log) {
            if (using_fast_guard) {
                mlog_fast_reader_guard_leave();
            }
            MLOG_HOT_INCR(mlog_get_ex);
            return NULL;
        }
        struct mlog *log = &heap.mlogs[log_id];
        if (it->log_id != log_id) {
            if (using_fast_guard) {
                mlog_fast_reader_guard_leave();
            } else if (!no_gc_fast) {
                _log_wref_dec(log);
            }
            MLOG_HOT_INCR(mlog_get_ex);
            return NULL;
        }
        if (!using_fast_guard) {
            bool relocating =
                (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0) ||
                (__atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0);
            if (relocating) {
                if (!no_gc_fast) {
                    _log_wref_dec(log);
                }
                goto slow_path;
            }
        }
        proc_time_i now = _item_get_now_cached();
        bool inacc = (log->accessible == 0);
        bool deleted = item_is_deleted(it);
        bool expired = item_is_expired(it, now);
        if (__builtin_expect(inacc || deleted || expired, 0)) {
            if (using_fast_guard) {
                mlog_fast_reader_guard_leave();
            } else if (!no_gc_fast) {
                _log_wref_dec(log);
            }
            if (inacc) {
                MLOG_HOT_INCR(mlog_get_miss_inacc);
                return NULL;
            }
            if (deleted) {
                MLOG_HOT_INCR(mlog_get_miss_del);
                return NULL;
            }
            MLOG_HOT_INCR(mlog_get_miss_exp);
            if (_item_get_do_expired_cleanup()) {
                uint8_t *base_now = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
                if (base_now != NULL) {
                    /*
                     * Under relocation, guarded get may return a backup-log
                     * pointer; compute offset only when pointer belongs to the
                     * current log base range.
                     */
                    uintptr_t p = (uintptr_t)it;
                    uintptr_t b = (uintptr_t)base_now;
                    uint32_t woff =
                        __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
                    if (p >= b && (p - b) < (uintptr_t)woff) {
                        uint32_t offset = (uint32_t)(p - b);
                        if (hashtable_evict_prehashed(key->data, key->len,
                                                      log_id, offset, hv)) {
                            if (!item_is_deleted(it)) {
                                size_t sz = item_size(it->klen, it->vlen, it->olen);
                                it->deleted = 1;
                                mlog_log_account_delete(log, (uint32_t)sz);
                            }
                            learnedindex_record_delete(log_id, offset,
                                                       it->expiration_time,
                                                       item_li_tracked(it));
                        }
                    }
                }
            }
            return NULL;
        }
        if (using_fast_guard) {
            if (g_fast_guard_hold_cnt < UINT32_MAX) {
                g_fast_guard_hold_cnt++;
            }
        }
    } else {
slow_path:
        mlog_heap_rdlock();
        it = hashtable_get_prehashed(key->data, key->len, hv, &log_id, cas);
        if (it != NULL) {
            if (log_id >= heap.n_log) {
                MLOG_HOT_INCR(mlog_get_ex);
                mlog_heap_rdunlock();
                return NULL;
            }
            struct mlog *log = &heap.mlogs[log_id];
            if (it->log_id != log_id) {
                MLOG_HOT_INCR(mlog_get_ex);
                mlog_heap_rdunlock();
                return NULL;
            }
            if (log->accessible == 0) {
                MLOG_HOT_INCR(mlog_get_miss_inacc);
                mlog_heap_rdunlock();
                return NULL;
            }
            if (item_is_deleted(it)) {
                MLOG_HOT_INCR(mlog_get_miss_del);
                mlog_heap_rdunlock();
                return NULL;
            }
            proc_time_i now = _item_get_now_cached();
            if (item_is_expired(it, now)) {
                MLOG_HOT_INCR(mlog_get_miss_exp);
                if (_item_get_do_expired_cleanup()) {
                    uint32_t offset = (uint32_t)((uint8_t *)it - log->base);
                    /*
                     * Lazy-expire cleanup: evict only if hash entry still points to
                     * this exact (log_id, offset) item, avoiding races with newer set.
                     */
                    if (hashtable_evict_prehashed(key->data, key->len,
                                                  log_id, offset, hv)) {
                        if (!item_is_deleted(it)) {
                            size_t sz = item_size(it->klen, it->vlen, it->olen);
                            it->deleted = 1;
                            mlog_log_account_delete(log, (uint32_t)sz);
                        }
                        li_delete = item_li_tracked(it);
                        li_log_id = log_id;
                        li_offset = offset;
                        li_exp = it->expiration_time;
                    }
                }
                mlog_heap_rdunlock();
                if (li_delete) {
                    learnedindex_record_delete(li_log_id, li_offset, li_exp,
                                               true);
                }
                return NULL;
            }
            _log_wref_inc(log);
            mlog_heap_rdunlock();
        } else {
            MLOG_HOT_INCR(mlog_get_miss_hash);
            mlog_heap_rdunlock();
        }
    }

    return it;
}

bool
item_get_status(const struct bstring *key)
{
    struct item *it;
    uint32_t log_id;
    uint64_t hv = _key_hash64_get_cached(key);
    uint8_t mode = _item_get_mode();
    bool lock_free = (mode & ITEM_GET_MODE_LOCK_FREE_BIT) != 0u;
    bool no_gc_fast = (mode & ITEM_GET_MODE_NO_GC_FAST_BIT) != 0u;
    bool fast_guard_mode =
        lock_free && !no_gc_fast &&
        ((mode & ITEM_GET_MODE_FAST_GUARD_BIT) != 0u);
    bool using_fast_guard = false;

    if (!lock_free) {
        it = item_get(key, NULL);
        if (it == NULL) {
            return false;
        }
        item_release(it);
        return true;
    }

    if (fast_guard_mode) {
        mlog_fast_reader_guard_enter();
        using_fast_guard = true;
        it = hashtable_get_guarded_prehashed_fast(key->data, key->len, hv,
                                                  &log_id, NULL);
    } else {
        it = no_gc_fast ?
            hashtable_get_prehashed(key->data, key->len, hv, &log_id, NULL) :
            hashtable_get_ref_prehashed(key->data, key->len, hv, &log_id, NULL);
    }
    if (it == NULL) {
        if (using_fast_guard) {
            mlog_fast_reader_guard_leave();
        }
        MLOG_HOT_INCR(mlog_get_miss_hash);
        return false;
    }
    if (log_id >= heap.n_log) {
        if (using_fast_guard) {
            mlog_fast_reader_guard_leave();
        }
        MLOG_HOT_INCR(mlog_get_ex);
        return false;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (it->log_id != log_id) {
        if (using_fast_guard) {
            mlog_fast_reader_guard_leave();
        } else if (!no_gc_fast) {
            _log_wref_dec(log);
        }
        MLOG_HOT_INCR(mlog_get_ex);
        return false;
    }
    if (!using_fast_guard) {
        bool relocating =
            (__atomic_load_n(&log->gc_relocating, __ATOMIC_RELAXED) != 0) ||
            (__atomic_load_n(&log->base_relocating, __ATOMIC_RELAXED) != 0);
        if (relocating) {
            if (!no_gc_fast) {
                _log_wref_dec(log);
            }
            it = item_get(key, NULL);
            if (it == NULL) {
                return false;
            }
            item_release(it);
            return true;
        }
    }

    proc_time_i now = _item_get_now_cached();
    bool inacc = (log->accessible == 0);
    bool deleted = item_is_deleted(it);
    bool expired = item_is_expired(it, now);
    if (__builtin_expect(inacc || deleted || expired, 0)) {
        if (using_fast_guard) {
            mlog_fast_reader_guard_leave();
        } else if (!no_gc_fast) {
            _log_wref_dec(log);
        }
        if (inacc) {
            MLOG_HOT_INCR(mlog_get_miss_inacc);
            return false;
        }
        if (deleted) {
            MLOG_HOT_INCR(mlog_get_miss_del);
            return false;
        }
        MLOG_HOT_INCR(mlog_get_miss_exp);
        if (_item_get_do_expired_cleanup()) {
            uint8_t *base_now = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
            if (base_now != NULL) {
                uintptr_t p = (uintptr_t)it;
                uintptr_t b = (uintptr_t)base_now;
                uint32_t woff =
                    __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
                if (p >= b && (p - b) < (uintptr_t)woff) {
                    uint32_t offset = (uint32_t)(p - b);
                    if (hashtable_evict_prehashed(key->data, key->len,
                                                  log_id, offset, hv)) {
                        if (!item_is_deleted(it)) {
                            size_t sz = item_size(it->klen, it->vlen, it->olen);
                            it->deleted = 1;
                            mlog_log_account_delete(log, (uint32_t)sz);
                        }
                        learnedindex_record_delete(log_id, offset,
                                                   it->expiration_time,
                                                   item_li_tracked(it));
                    }
                }
            }
        }
        return false;
    }

    if (using_fast_guard) {
        mlog_fast_reader_guard_leave();
    } else if (!no_gc_fast) {
        _log_wref_dec(log);
    }
    return true;
}

void
item_release(struct item *it)
{
    if (it == NULL) {
        return;
    }
    if (g_fast_guard_hold_cnt > 0) {
        g_fast_guard_hold_cnt--;
        mlog_fast_reader_guard_leave();
        return;
    }

    uint8_t mode = g_item_get_mode_cached;
    if (__builtin_expect((mode & ITEM_GET_MODE_VALID_BIT) == 0u, 0)) {
        bool lock_free = false;
        bool no_gc_fast = false;
        bool fast_guard_allowed = false;
        _item_get_mode_snapshot(&lock_free, &no_gc_fast, &fast_guard_allowed);
        (void)fast_guard_allowed;
        if (lock_free && no_gc_fast) {
            return;
        }
    } else if ((mode & (ITEM_GET_MODE_LOCK_FREE_BIT | ITEM_GET_MODE_NO_GC_FAST_BIT)) ==
               (ITEM_GET_MODE_LOCK_FREE_BIT | ITEM_GET_MODE_NO_GC_FAST_BIT)) {
        return;
    }

    uint32_t log_id = it->log_id;
    if (log_id < heap.n_log) {
        _log_wref_dec(&heap.mlogs[log_id]);
    }
}

item_rstatus_e
item_reserve_with_ttl(struct item **it_p, const struct bstring *key,
                      const struct bstring *val, uint32_t vlen, uint8_t olen,
                      delta_time_i ttl)
{
    struct item *it;
    g_last_reserved_item = NULL;
    g_last_reserved_inplace_update = 0;
    size_t sz = item_size(key->len, vlen, olen);
    MLOG_OBS_INC(g_obs_reserve_calls);

    if (sz > heap.heap_size) {
        *it_p = NULL;
        return ITEM_EOVERSIZED;
    }

    uint32_t exp_time = (ttl > 0) ? (time_proc_sec() + (uint32_t)ttl) : 0;
    uint64_t key_hash64 = _key_hash64_get_cached(key);
    uint32_t key_hash = (uint32_t)key_hash64;
    bool heap_can_expand = mlog_heap_can_expand(sz);
    bool single_front = _single_front_thread_mode();
#if MID_SHORTTTL_HASH_ADMIT_ENABLE
    if (single_front &&
        !heap_can_expand &&
        heap.heap_size >= MID_SHORTTTL_HASH_ADMIT_HEAP_MIN &&
        heap.heap_size <= MID_SHORTTTL_HASH_ADMIT_HEAP_MAX &&
        exp_time != 0 &&
        (uint32_t)ttl <= MID_SHORTTTL_HASH_ADMIT_MAX_TTL_SEC &&
        ((uint32_t)key_hash64 & MID_SHORTTTL_HASH_ADMIT_REJECT_MASK) != 0) {
        *it_p = NULL;
        return ITEM_ENOMEM;
    }
#endif
    if (_try_inplace_update_existing(it_p, key, val, vlen, olen, exp_time,
                                     key_hash64, single_front,
                                     heap_can_expand)) {
        g_alloc_fail_streak = 0;
        if (g_primary_fast_fail_pressure > PRIMARY_FAST_FAIL_PRESSURE_DEC) {
            g_primary_fast_fail_pressure -= PRIMARY_FAST_FAIL_PRESSURE_DEC;
        } else {
            g_primary_fast_fail_pressure = 0;
        }
        return ITEM_OK;
    }
    bool steady_no_pressure_mode =
        single_front &&
        heap_can_expand &&
        g_alloc_fail_streak == 0 &&
        heap.n_log > 0;
    uint32_t steady_base_log_id = UINT32_MAX;
    if (single_front &&
        heap_can_expand &&
        g_alloc_fail_streak == 0 &&
        heap.n_log > 0) {
        uint32_t nlog = heap.n_log;
        bool hash_route =
            (heap.heap_size <= SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX) ||
            (exp_time == 0 &&
             heap.heap_size >= MID_HEAP_SIMPLE_PLACEMENT_HEAP_MIN);
        uint32_t fast_log_id = hash_route
            ? (key_hash % nlog)
            : EHR_get_node(exp_time, key_hash);
        steady_base_log_id = fast_log_id;
        if (fast_log_id < heap.n_log) {
            it = _try_log_reserve_item(fast_log_id, sz, single_front);
            if (it != NULL) {
                g_alloc_fail_streak = 0;
                MLOG_ALLOC_INCR(item_alloc);
                MLOG_OBS_INC(g_obs_primary_fast_hit);
                _obs_record_base_route((int32_t)fast_log_id);
                _obs_record_final_route(fast_log_id, fast_log_id,
                                        ROUTE_SRC_PRIMARY_FAST);
                _item_define(it, key, val, olen, exp_time, fast_log_id, sz);
                g_last_reserved_item = it;
                g_last_reserved_hv = key_hash64;
                *it_p = it;
                return ITEM_OK;
            }
            /*
             * Keep steady-state set path out of the heavy fallback machinery:
             * on primary fail, try one EHR-alternative candidate immediately.
             */
            if (exp_time != 0 && heap.n_log > 1) {
                uint32_t alt_fast_log_id =
                    EHR_get_node(exp_time, key_hash + 0x9E3779B1u);
                if (alt_fast_log_id < heap.n_log &&
                    alt_fast_log_id != fast_log_id) {
                    it = _try_log_reserve_item(alt_fast_log_id, sz, single_front);
                    if (it != NULL) {
                        _fallback_log_cache_update_fast((int32_t)fast_log_id,
                                                        (int32_t)alt_fast_log_id);
                        g_alloc_fail_streak = 0;
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_alt_pick_hit);
                        _obs_record_base_route((int32_t)fast_log_id);
                        _obs_record_final_route(fast_log_id, alt_fast_log_id,
                                                ROUTE_SRC_ALT_PICK);
                        _item_define(it, key, val, olen, exp_time,
                                     alt_fast_log_id, sz);
                        g_last_reserved_item = it;
                        g_last_reserved_hv = key_hash64;
                        *it_p = it;
                        return ITEM_OK;
                    }
                }
            }
        }
    }
    /*
     * Steady-state fallback:
     * keep single-thread no-pressure set path short by doing one direct
     * allocator fallback before entering the full pressure/probe machinery.
     */
    if (steady_no_pressure_mode &&
        steady_base_log_id < heap.n_log) {
        int32_t fast_log_id = (int32_t)steady_base_log_id;
        it = _item_alloc(sz, &fast_log_id, true, key_hash64);
        if (it != NULL &&
            fast_log_id >= 0 &&
            fast_log_id < (int32_t)heap.n_log) {
            _obs_record_base_route((int32_t)steady_base_log_id);
            _obs_record_final_route(steady_base_log_id, (uint32_t)fast_log_id,
                                    ROUTE_SRC_ALLOC);
            _item_define(it, key, val, olen, exp_time,
                         (uint32_t)fast_log_id, sz);
            g_last_reserved_item = it;
            g_last_reserved_hv = key_hash64;
            *it_p = it;
            return ITEM_OK;
        }
    }
    bool pressure_admit_mode =
        single_front &&
        heap.heap_size <= ADMIT_DK_MAX_HEAP &&
        !heap_can_expand &&
        g_alloc_fail_streak >= ADMIT_DK_PRESSURE_STREAK;
    bool pressure_admit_seen = true;
    if (pressure_admit_mode) {
        pressure_admit_seen = _admit_doorkeeper_seen(key_hash64);
    }
    bool pressure_admit_reject_mode =
#if ADMIT_DK_REJECT_ENABLE
        pressure_admit_mode &&
        heap.heap_size >= ADMIT_DK_REJECT_MIN_HEAP &&
        g_alloc_fail_streak >= ADMIT_DK_REJECT_MIN_FAIL_STREAK &&
        g_primary_fast_fail_pressure >= ADMIT_DK_REJECT_MIN_FAIL_PRESSURE;
#else
        false;
#endif
    if (pressure_admit_reject_mode && !pressure_admit_seen) {
        *it_p = NULL;
        return ITEM_ENOMEM;
    }
#if LARGE_SHORTTTL_DK_ENABLE
    bool large_shortttl_admit_mode =
        single_front &&
        !heap_can_expand &&
        heap.heap_size >= LARGE_SHORTTTL_DK_HEAP_MIN &&
        exp_time != 0 &&
        (uint32_t)ttl <= LARGE_SHORTTTL_DK_MAX_TTL_SEC &&
        g_alloc_fail_streak >= LARGE_SHORTTTL_DK_MIN_FAIL_STREAK &&
        g_primary_fast_fail_pressure >=
            LARGE_SHORTTTL_DK_MIN_FAIL_PRESSURE;
    if (large_shortttl_admit_mode &&
        !_admit_doorkeeper_seen(key_hash64)) {
        *it_p = NULL;
        return ITEM_ENOMEM;
    }
#endif
    bool lock_free_single_front =
        hashtable_lock_free_mode() && single_front;
    bool prefer_pressure_first =
        lock_free_single_front &&
        heap.heap_size <= TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX &&
        !heap_can_expand &&
        g_alloc_fail_streak >= TTL_PRESSURE_RECLAIM_TINY_MIN_FAIL_STREAK;
    bool small_simple_hash_placement =
        single_front &&
        (heap.heap_size <= SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX);
    bool mid_simple_hash_placement =
        single_front &&
        (exp_time == 0 ||
         heap.heap_size < MID_HEAP_TTL_EHR_PLACEMENT_HEAP_MIN) &&
        (heap.heap_size >= MID_HEAP_SIMPLE_PLACEMENT_HEAP_MIN) &&
        (heap.heap_size < MID_HEAP_SIMPLE_PLACEMENT_HEAP_MAX) &&
        (g_alloc_fail_streak < MID_HEAP_SIMPLE_PLACEMENT_FAIL_STREAK_MAX);
    bool large_simple_hash_placement =
        single_front &&
        (heap.heap_size >= LARGE_HEAP_SIMPLE_PLACEMENT_HEAP_MIN);
    bool large_ttl_steady_hash_route =
        single_front &&
        exp_time != 0 &&
        heap.heap_size >= LARGE_HEAP_SIMPLE_PLACEMENT_HEAP_MIN &&
        heap_can_expand &&
        g_alloc_fail_streak < EHR_ALT_PICK_MIN_FAIL_STREAK &&
        g_primary_fast_fail_pressure < EHR_MULTI_CHOICE_MIN_FAIL_PRESSURE;
    bool simple_hash_placement =
        small_simple_hash_placement ||
        mid_simple_hash_placement ||
        large_simple_hash_placement;
    bool ehr_best_pick_under_pressure =
        !single_front ||
        !heap_can_expand ||
        g_alloc_fail_streak >= EHR_ALT_PICK_MIN_FAIL_STREAK ||
        g_primary_fast_fail_pressure >= EHR_MULTI_CHOICE_MIN_FAIL_PRESSURE ||
        (single_front &&
         exp_time != 0 &&
         heap.heap_size > (size_t)(1ULL << 30) &&
         g_primary_fast_fail_pressure >=
             LARGE_EHR_SUBSET_FAIL_PRESSURE_KB8);
    bool pressure_alt_pick_mode =
        exp_time != 0 &&
        !simple_hash_placement &&
        heap.n_log > 1 &&
        heap.heap_size > (size_t)(1ULL << 30) &&
        heap_can_expand &&
        g_alloc_fail_streak >= EHR_ALT_PICK_MIN_FAIL_STREAK;
    bool proactive_mid_alt_pick_mode =
        single_front &&
        exp_time != 0 &&
        !simple_hash_placement &&
        heap.n_log > 1 &&
        heap.heap_size >= MID_HEAP_SIMPLE_PLACEMENT_HEAP_MIN &&
        heap.heap_size < MID_HEAP_SIMPLE_PLACEMENT_HEAP_MAX;
    int32_t log_id;
    if (simple_hash_placement || large_ttl_steady_hash_route) {
        uint32_t nlog = (heap.n_log == 0) ? 1u : heap.n_log;
        MLOG_OBS_INC(g_obs_route_simple_hash);
        uint32_t base = (uint32_t)(key_hash % nlog);
        if (exp_time == 0 &&
            nlog > 1u &&
            heap.heap_size >= NO_TTL_2CHOICE_HEAP_MIN &&
            (!heap_can_expand ||
             g_primary_fast_fail_pressure >=
                 NO_TTL_2CHOICE_MIN_FAIL_PRESSURE)) {
            /*
             * When heap cannot expand, primary log skew directly turns into
             * reserve-fail/probe cost. Enable 2-choice early to keep write
             * placement balanced from the start of replay.
             */
            uint32_t stride =
                (uint32_t)((key_hash64 >> 32) % (uint64_t)(nlog - 1u)) + 1u;
            uint32_t alt = base + stride;
            if (alt >= nlog) {
                alt %= nlog;
            }
            bool base_ok = _log_fast_reserve_eligible(base, sz);
            bool alt_ok = _log_fast_reserve_eligible(alt, sz);
            if ((!base_ok && alt_ok) ||
                (base_ok && alt_ok &&
                 _log_fast_remaining_bytes(alt) >
                     _log_fast_remaining_bytes(base) + (sz >> 1))) {
                base = alt;
            }
        }
        log_id = (int32_t)base;
    } else {
        MLOG_OBS_INC(g_obs_route_ehr);
        log_id = (int32_t)EHR_get_node(exp_time, key_hash);
        if (heap.n_log > 1 && ehr_best_pick_under_pressure) {
            int32_t best_log =
                _pick_best_ehr_log_candidate(exp_time, key_hash, sz, log_id);
            if (best_log >= 0 && best_log < (int32_t)heap.n_log) {
                log_id = best_log;
            }
        }
    }
    int32_t route_base_log_id = log_id;
    uint32_t base_log_id_obs =
        (route_base_log_id >= 0 && route_base_log_id < (int32_t)heap.n_log)
            ? (uint32_t)route_base_log_id
            : UINT32_MAX;
    _obs_record_base_route(route_base_log_id);

    if (lock_free_single_front &&
        exp_time != 0 &&
        heap.n_log > 1 &&
        !heap_can_expand &&
        g_primary_fast_fail_pressure >= FALLBACK_PREF_MIN_FAIL_PRESSURE &&
        route_base_log_id >= 0 &&
        route_base_log_id < (int32_t)heap.n_log) {
        int32_t cached_pref =
            _fallback_log_cache_pick_fast(route_base_log_id, sz);
        if (cached_pref >= 0 && cached_pref < (int32_t)heap.n_log) {
            log_id = cached_pref;
        }
    }

    /*
     * Two-choice preselect is useful under pressure, but running it on every
     * set adds avoidable overhead on steady-state fast path.
     */
    bool preselect_under_pressure =
        !heap_can_expand ||
        (g_primary_fast_fail_pressure >= EXPANDABLE_PRESELECT_MIN_FAIL_PRESSURE) ||
        (g_alloc_fail_streak >= EHR_ALT_PICK_MIN_FAIL_STREAK) ||
        (!heap_can_expand &&
         g_primary_fast_fail_pressure >= FALLBACK_PREF_MIN_FAIL_PRESSURE);
    bool enable_two_choice_preselect =
        (log_id >= 0 &&
         log_id < (int32_t)heap.n_log &&
         heap.n_log > 1 &&
         (preselect_under_pressure || (!single_front && exp_time != 0)));
    if (enable_two_choice_preselect) {
        uint32_t base = (uint32_t)log_id;
        uint32_t alt = base;
        if (simple_hash_placement) {
            uint32_t stride =
                (uint32_t)((key_hash64 >> 32) % (uint64_t)(heap.n_log - 1u)) + 1u;
            alt = base + stride;
            if (alt >= heap.n_log) {
                alt %= heap.n_log;
            }
        } else if (exp_time != 0) {
            alt = EHR_get_node(exp_time, key_hash + 0x9E3779B1u);
        }
        if (alt < heap.n_log && alt != base) {
            size_t base_rem = _log_fast_remaining_bytes(base);
            size_t alt_rem = _log_fast_remaining_bytes(alt);
            bool base_ok =
                (base_rem >= sz) && _log_fast_route_writable(base);
            bool alt_ok =
                (alt_rem >= sz) && _log_fast_route_writable(alt);
            bool mt_balance = (!single_front && !simple_hash_placement);
            bool choose_alt = false;
            if ((!base_ok && alt_ok) ||
                (base_ok && alt_ok &&
                 ((mt_balance && alt_rem > base_rem) ||
                  (!mt_balance && alt_rem > base_rem + (sz >> 1))))) {
                choose_alt = true;
            } else if (mt_balance && base_ok && alt_ok &&
                       alt_rem == base_rem &&
                       ((key_hash64 >> 60) & 0x1ULL) != 0) {
                choose_alt = true;
            }
            if (choose_alt) {
                log_id = (int32_t)alt;
            }
        }
    }

    bool primary_fast_failed = false;
    if (log_id >= 0 && log_id < (int32_t)heap.n_log) {
        uint32_t primary_log_id = (uint32_t)log_id;
        it = _try_log_reserve_item(primary_log_id, sz, single_front);
        if (it != NULL) {
            g_alloc_fail_streak = 0;
            MLOG_ALLOC_INCR(item_alloc);
            MLOG_OBS_INC(g_obs_primary_fast_hit);
            _obs_record_final_route(base_log_id_obs, primary_log_id,
                                    ROUTE_SRC_PRIMARY_FAST);
            _item_define(it, key, val, olen, exp_time, primary_log_id, sz);
            g_last_reserved_item = it;
            g_last_reserved_hv = key_hash64;
            *it_p = it;
            return ITEM_OK;
        } else {
            primary_fast_failed = true;
        }
    } else {
        primary_fast_failed = true;
    }
    if (primary_fast_failed) {
        uint32_t fail_pressure_inc =
            heap_can_expand ? 1u : PRIMARY_FAST_FAIL_PRESSURE_INC;
        if (g_primary_fast_fail_pressure <=
            UINT32_MAX - fail_pressure_inc) {
            g_primary_fast_fail_pressure += fail_pressure_inc;
        } else {
            g_primary_fast_fail_pressure = UINT32_MAX;
        }
        MLOG_OBS_INC(g_obs_primary_fast_fail);
        _obs_note_primary_fast_fail_reason(log_id, sz);
    } else {
        if (g_primary_fast_fail_pressure > PRIMARY_FAST_FAIL_PRESSURE_DEC) {
            g_primary_fast_fail_pressure -= PRIMARY_FAST_FAIL_PRESSURE_DEC;
        } else {
            g_primary_fast_fail_pressure = 0;
        }
    }

    if (primary_fast_failed &&
        single_front &&
        heap_can_expand &&
        log_id >= 0 &&
        log_id < (int32_t)heap.n_log) {
        uint32_t primary_log_id = (uint32_t)log_id;
        struct mlog *primary_log = &heap.mlogs[primary_log_id];
        bool gc_busy =
            (__atomic_load_n(&primary_log->gc_in_progress, __ATOMIC_RELAXED) != 0) ||
            (__atomic_load_n(&primary_log->gc_relocating, __ATOMIC_RELAXED) != 0) ||
            (__atomic_load_n(&primary_log->base_relocating, __ATOMIC_RELAXED) != 0);
        if (!gc_busy &&
            _log_fast_remaining_bytes(primary_log_id) < sz &&
            mlog_heap_can_expand(sz) &&
            log_expand_by_size(primary_log_id, sz)) {
            it = _try_log_reserve_item(primary_log_id, sz, single_front);
            if (it != NULL) {
                g_alloc_fail_streak = 0;
                MLOG_ALLOC_INCR(item_alloc);
                MLOG_OBS_INC(g_obs_item_alloc_expand_hit);
                _obs_record_final_route(base_log_id_obs, primary_log_id,
                                        ROUTE_SRC_ALLOC);
                _item_define(it, key, val, olen, exp_time, primary_log_id, sz);
                g_last_reserved_item = it;
                g_last_reserved_hv = key_hash64;
                *it_p = it;
                return ITEM_OK;
            }
        }
    }

    if ((pressure_alt_pick_mode || proactive_mid_alt_pick_mode) &&
        primary_fast_failed &&
        log_id >= 0 &&
        log_id < (int32_t)heap.n_log) {
        MLOG_OBS_INC(g_obs_alt_pick_attempt);
        uint32_t base_log_id = (uint32_t)log_id;
        uint32_t alt = EHR_get_node(exp_time, key_hash + 0x9E3779B1u);
        if (alt < heap.n_log && alt != base_log_id) {
            size_t base_rem = _log_fast_remaining_bytes(base_log_id);
            size_t alt_rem = _log_fast_remaining_bytes(alt);
            bool base_ok =
                (base_rem >= sz) && _log_fast_route_writable(base_log_id);
            bool alt_ok =
                (alt_rem >= sz) && _log_fast_route_writable(alt);
            bool pick_alt =
                (!base_ok && alt_ok) ||
                (base_ok && alt_ok && alt_rem > base_rem + (sz >> 1));
            if (pick_alt) {
                it = _try_log_reserve_item(alt, sz, single_front);
                if (it != NULL) {
                    _fallback_log_cache_update_fast(route_base_log_id,
                                                    (int32_t)alt);
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_alt_pick_hit);
                    _obs_record_final_route(base_log_id_obs, alt,
                                            ROUTE_SRC_ALT_PICK);
                    _item_define(it, key, val, olen, exp_time, alt, sz);
                    g_last_reserved_item = it;
                    g_last_reserved_hv = key_hash64;
                    *it_p = it;
                    return ITEM_OK;
                }
            }
        }
    }

    if (mid_simple_hash_placement &&
        primary_fast_failed &&
        exp_time != 0 &&
        log_id >= 0 &&
        log_id < (int32_t)heap.n_log &&
        heap.n_log > 1) {
        uint32_t base_log_id = (uint32_t)log_id;
        uint32_t alt = EHR_get_node(exp_time, key_hash);
        if (alt < heap.n_log &&
            alt != base_log_id) {
            it = _try_log_reserve_item(alt, sz, single_front);
            if (it != NULL) {
                _fallback_log_cache_update_fast(route_base_log_id,
                                                (int32_t)alt);
                g_alloc_fail_streak = 0;
                MLOG_ALLOC_INCR(item_alloc);
                MLOG_OBS_INC(g_obs_alt_pick_hit);
                _obs_record_final_route(base_log_id_obs, alt,
                                        ROUTE_SRC_SMALL_EHR);
                _item_define(it, key, val, olen, exp_time, alt, sz);
                g_last_reserved_item = it;
                g_last_reserved_hv = key_hash64;
                *it_p = it;
                return ITEM_OK;
            }
        }
    }

    if (large_simple_hash_placement &&
        primary_fast_failed &&
        exp_time != 0 &&
        log_id >= 0 &&
        log_id < (int32_t)heap.n_log &&
        heap.n_log > 1) {
        uint32_t base_log_id = (uint32_t)log_id;
        uint32_t alt = EHR_get_node(exp_time, key_hash);
        if (alt < heap.n_log &&
            alt != base_log_id) {
            it = _try_log_reserve_item(alt, sz, single_front);
            if (it != NULL) {
                _fallback_log_cache_update_fast(route_base_log_id,
                                                (int32_t)alt);
                g_alloc_fail_streak = 0;
                MLOG_ALLOC_INCR(item_alloc);
                MLOG_OBS_INC(g_obs_alt_pick_hit);
                _obs_record_final_route(base_log_id_obs, alt,
                                        ROUTE_SRC_SMALL_EHR);
                _item_define(it, key, val, olen, exp_time, alt, sz);
                g_last_reserved_item = it;
                g_last_reserved_hv = key_hash64;
                *it_p = it;
                return ITEM_OK;
            }
        }
    }

    if (small_simple_hash_placement &&
        primary_fast_failed &&
        exp_time != 0 &&
        heap.heap_size <= SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX &&
        heap.n_log > 1 &&
        g_alloc_fail_streak >= SMALL_HEAP_EHR_REROUTE_FAIL_STREAK) {
        uint32_t base_log_id = (uint32_t)log_id;
        uint32_t alt = EHR_get_node(exp_time, key_hash);
        if (alt < heap.n_log && alt != base_log_id) {
            size_t base_rem = _log_fast_remaining_bytes(base_log_id);
            size_t alt_rem = _log_fast_remaining_bytes(alt);
            bool base_ok =
                (base_rem >= sz) && _log_fast_route_writable(base_log_id);
            bool alt_ok =
                (alt_rem >= sz) && _log_fast_route_writable(alt);
            bool base_low_space =
                _log_tiny_low_remaining(base_log_id, sz) ||
                _log_unreclaimable_low_space(base_log_id, sz);
            bool early_pick_alt =
                (!base_ok && alt_ok) ||
                (base_low_space && alt_ok);
            bool late_balance_pick_alt =
                (g_alloc_fail_streak >=
                 SMALL_HEAP_SIMPLE_PLACEMENT_FAIL_STREAK_MAX) &&
                base_ok && alt_ok && alt_rem > base_rem + sz;
            bool pick_alt =
                early_pick_alt || late_balance_pick_alt;
            if (pick_alt) {
                log_id = (int32_t)alt;
                it = _try_log_reserve_item(alt, sz, single_front);
                if (it != NULL) {
                    _fallback_log_cache_update_fast(route_base_log_id,
                                                    (int32_t)alt);
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_alt_pick_hit);
                    _obs_record_final_route(base_log_id_obs, alt,
                                            ROUTE_SRC_SMALL_EHR);
                    _item_define(it, key, val, olen, exp_time, alt, sz);
                    g_last_reserved_item = it;
                    g_last_reserved_hv = key_hash64;
                    *it_p = it;
                    return ITEM_OK;
                }
            }
        }
    }

    if (lock_free_single_front) {
        if (primary_fast_failed &&
            heap.n_log > 1 &&
            log_id >= 0 &&
            log_id < (int32_t)heap.n_log) {
            int32_t cached_alt =
                _fallback_log_cache_pick_fast(route_base_log_id, sz);
            if (cached_alt >= 0) {
                it = _try_log_reserve_item((uint32_t)cached_alt, sz, single_front);
                if (it != NULL) {
                    _fallback_log_cache_update_fast(route_base_log_id, cached_alt);
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_probe_hit);
                    _obs_record_final_route(base_log_id_obs,
                                            (uint32_t)cached_alt,
                                            ROUTE_SRC_PROBE);
                    _item_define(it, key, val, olen, exp_time,
                                 (uint32_t)cached_alt, sz);
                    g_last_reserved_item = it;
                    g_last_reserved_hv = key_hash64;
                    *it_p = it;
                    return ITEM_OK;
                }
            }
        }

        bool preprobe_reclaim_eligible =
            primary_fast_failed &&
            !mlog_heap_can_expand(sz) &&
            log_id >= 0 &&
            _ttl_postfail_reclaim_frontdoor_open((uint32_t)log_id, sz);
        if (preprobe_reclaim_eligible) {
            MLOG_OBS_INC(g_obs_pressure_preprobe_attempt);
            if (_try_ttl_pressure_reclaim_for_new_insert(key, sz, &log_id, &it,
                                                         true)) {
                _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                                        ROUTE_SRC_PREPROBE_RECLAIM);
                _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
                g_last_reserved_item = it;
                g_last_reserved_hv = key_hash64;
                *it_p = it;
                MLOG_OBS_INC(g_obs_pressure_preprobe_hit);
                return ITEM_OK;
            }
        }
        if (primary_fast_failed &&
            small_simple_hash_placement &&
            heap.heap_size <= SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX &&
            heap.n_log > 1 &&
            g_alloc_fail_streak >= SMALL_HEAP_BESTALT_FAIL_STREAK &&
            (_log_tiny_low_remaining((uint32_t)log_id, sz) ||
             _log_unreclaimable_low_space((uint32_t)log_id, sz))) {
            int32_t best_alt =
                _find_max_remaining_log((uint32_t)log_id, sz, NULL);
            if (best_alt >= 0) {
                log_id = best_alt;
                it = _try_log_reserve_item((uint32_t)best_alt, sz, single_front);
                if (it != NULL) {
                    _fallback_log_cache_update_fast(route_base_log_id, best_alt);
                    g_alloc_fail_streak = 0;
                    MLOG_ALLOC_INCR(item_alloc);
                    MLOG_OBS_INC(g_obs_probe_hit);
                    _obs_record_final_route(base_log_id_obs, (uint32_t)best_alt,
                                            ROUTE_SRC_BESTALT);
                    _item_define(it, key, val, olen, exp_time, (uint32_t)best_alt, sz);
                    g_last_reserved_item = it;
                    g_last_reserved_hv = key_hash64;
                    *it_p = it;
                    return ITEM_OK;
                }
            }
        }
        if (heap.n_log > 1) {
            uint32_t base_log = (uint32_t)log_id;
            uint32_t max_steps = heap.n_log - 1;
            uint32_t step_cap = small_simple_hash_placement ? 16u : 4u;
            if (small_simple_hash_placement &&
                heap.heap_size <= SMALL_HEAP_SIMPLE_PLACEMENT_HEAP_MAX) {
                if (g_alloc_fail_streak >= 64u) {
                    step_cap = 12u;
                } else if (g_alloc_fail_streak >=
                           TTL_PRESSURE_FORCE_RECLAIM_TINY_MIN_FAIL_STREAK) {
                    step_cap = 8u;
                } else if (step_cap > 8u) {
                    step_cap = 8u;
                }
            }
            if (!small_simple_hash_placement) {
                if (single_front) {
                    if (g_alloc_fail_streak >= 512u) {
                        step_cap = 16u;
                    } else if (g_alloc_fail_streak >= 128u) {
                        step_cap = 12u;
                    } else if (g_alloc_fail_streak >=
                               TTL_PRESSURE_RECLAIM_MIN_FAIL_STREAK) {
                        step_cap = 8u;
                    }
                    if (!mlog_heap_can_expand(sz) &&
                        heap.heap_size <= TTL_PRESSURE_FORCE_RECLAIM_SMALL_HEAP_MAX &&
                        step_cap > 4u) {
                        step_cap = 4u;
                    }
                }
            }
            if (max_steps > step_cap) {
                max_steps = step_cap;
            }
            bool use_rr_probe =
                small_simple_hash_placement &&
                heap.heap_size <= TTL_PRESSURE_RECLAIM_TINY_HEAP_MAX;
            if (use_rr_probe) {
                uint32_t rr_budget = SMALL_HEAP_RR_PROBE_BUDGET_LOW;
                if (g_alloc_fail_streak >= SMALL_HEAP_BESTALT_FAIL_STREAK) {
                    rr_budget = SMALL_HEAP_RR_PROBE_BUDGET_HIGH;
                } else if (g_alloc_fail_streak >=
                           SMALL_HEAP_EHR_REROUTE_FAIL_STREAK) {
                    rr_budget = SMALL_HEAP_RR_PROBE_BUDGET_MID;
                }
                if (rr_budget > max_steps) {
                    rr_budget = max_steps;
                }
                MLOG_OBS_INC(g_obs_probe_rr_path);
                int32_t alt =
                    _find_first_fit_log_rr(base_log, sz, NULL, rr_budget,
                                           0u);
                MLOG_OBS_ADD(g_obs_probe_steps, rr_budget);
                if (alt >= 0) {
                    it = _try_log_reserve_item((uint32_t)alt, sz, single_front);
                    if (it != NULL) {
                        _fallback_log_cache_update_fast(route_base_log_id, alt);
                        g_alloc_fail_streak = 0;
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_probe_hit);
                        _obs_record_final_route(base_log_id_obs, (uint32_t)alt,
                                                ROUTE_SRC_PROBE);
                        _item_define(it, key, val, olen, exp_time, (uint32_t)alt, sz);
                        g_last_reserved_item = it;
                        g_last_reserved_hv = key_hash64;
                        *it_p = it;
                        return ITEM_OK;
                    }
                }
            } else {
                MLOG_OBS_INC(g_obs_probe_stride_path);
                uint32_t stride = 1u;
                if (heap.n_log > 2) {
                    stride = (uint32_t)((key_hash64 >> 32) %
                                        (uint64_t)(heap.n_log - 1u)) +
                             1u;
                    if (stride >= heap.n_log) {
                        stride = 1u;
                    }
                }
                for (uint32_t step = 1; step <= max_steps; step++) {
                    MLOG_OBS_ADD(g_obs_probe_steps, 1);
                    uint32_t alt = base_log + (step * stride);
                    if (alt >= heap.n_log) {
                        alt %= heap.n_log;
                    }
                    it = _try_log_reserve_item(alt, sz, single_front);
                    if (it != NULL) {
                        _fallback_log_cache_update_fast(route_base_log_id,
                                                        (int32_t)alt);
                        g_alloc_fail_streak = 0;
                        MLOG_ALLOC_INCR(item_alloc);
                        MLOG_OBS_INC(g_obs_probe_hit);
                        _obs_record_final_route(base_log_id_obs, alt,
                                                ROUTE_SRC_PROBE);
                        _item_define(it, key, val, olen, exp_time, alt, sz);
                        g_last_reserved_item = it;
                        g_last_reserved_hv = key_hash64;
                        *it_p = it;
                        return ITEM_OK;
                    }
                }
            }

        }

        if (prefer_pressure_first && _ttl_pressure_reclaim_frontdoor_open(sz)) {
            MLOG_OBS_INC(g_obs_pressure_first_attempt);
            if (_try_ttl_pressure_reclaim_for_new_insert(key, sz, &log_id, &it,
                                                         false)) {
                _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                                        ROUTE_SRC_PRESSURE_FIRST);
                _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
                g_last_reserved_item = it;
                g_last_reserved_hv = key_hash64;
                *it_p = it;
                MLOG_OBS_INC(g_obs_pressure_first_hit);
                return ITEM_OK;
            }
        }

        if (exp_time != 0 &&
            !simple_hash_placement &&
            heap.heap_size > (size_t)(1ULL << 30) &&
            g_alloc_fail_streak >= TTL_PRESSURE_RECLAIM_MIN_FAIL_STREAK &&
            _log_unreclaimable_low_space((uint32_t)log_id, sz) &&
            EHR_try_grow_bucket(exp_time)) {
            int32_t grown_log_id = (int32_t)EHR_get_node(exp_time, key_hash);
            if (grown_log_id >= 0 && grown_log_id < (int32_t)heap.n_log) {
                log_id = grown_log_id;
            }
        }

        bool alloc_ehr_retried = false;
        it = _item_alloc(sz, &log_id, primary_fast_failed, key_hash64);
        if (it == NULL && exp_time != 0 && !simple_hash_placement) {
            bool reroute = EHR_try_grow_bucket(exp_time);
            if (!reroute &&
                g_alloc_fail_streak >= EHR_ROTATE_MIN_FAIL_STREAK) {
                reroute = EHR_try_rotate_bucket(exp_time);
            }
            if (reroute) {
                int32_t grown_log_id = (int32_t)EHR_get_node(exp_time, key_hash);
                if (grown_log_id >= 0 && grown_log_id < (int32_t)heap.n_log) {
                    log_id = grown_log_id;
                }
                it = _item_alloc(sz, &log_id, false, key_hash64);
                alloc_ehr_retried = true;
            }
        }
        if (it == NULL &&
            log_id >= 0 &&
            !mlog_heap_can_expand(sz) &&
            _ttl_postfail_reclaim_frontdoor_open((uint32_t)log_id, sz) &&
            _try_ttl_pressure_reclaim_for_new_insert(key, sz, &log_id, &it,
                                                     true)) {
            _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                                    ROUTE_SRC_POSTFAIL_RECLAIM);
            _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
            g_last_reserved_item = it;
            g_last_reserved_hv = key_hash64;
            *it_p = it;
            return ITEM_OK;
        }
        if (it == NULL &&
            ((!single_front &&
              heap.heap_size >= (size_t)(16ULL << 30)) ||
             _ttl_pressure_reclaim_frontdoor_open(sz)) &&
            _try_ttl_pressure_reclaim_for_new_insert(key, sz, &log_id, &it,
                                                     false)) {
            _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                                    ROUTE_SRC_PRESSURE_RECLAIM);
            _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
            g_last_reserved_item = it;
            g_last_reserved_hv = key_hash64;
            *it_p = it;
            return ITEM_OK;
        }
        if (it == NULL) {
            uint64_t emit = ++g_item_reserve_fail_log_emit;
            if ((emit & ((1u << 16) - 1u)) == 1u) {
                log_warn("item reservation failed (suppressed=%" PRIu64 ")",
                         emit - 1);
            }
            *it_p = NULL;
            return ITEM_ENOMEM;
        }
        _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                                alloc_ehr_retried ? ROUTE_SRC_ALLOC_EHR_RETRY
                                                  : ROUTE_SRC_ALLOC);
        _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
        g_last_reserved_item = it;
        g_last_reserved_hv = key_hash64;
        *it_p = it;
        return ITEM_OK;
    }

    bool space_first_mode =
        (g_alloc_fail_streak >= ALLOC_FAIL_SPACE_FIRST_STREAK) &&
        !mlog_heap_can_expand(sz);
    if (space_first_mode) {
        proc_time_fine_i now_us = _mono_us_coarse();
        int32_t alt = _fallback_log_cache_pick(log_id, sz, NULL, now_us);
        if (alt < 0) {
            alt = _find_max_remaining_log((uint32_t)log_id, sz, NULL);
            if (alt >= 0) {
                _fallback_log_cache_update(log_id, alt, now_us);
            }
        }
        if (alt >= 0) {
            log_id = alt;
        }
    }
    uint32_t ehr_retry = 0;
    uint32_t max_ehr_retry = LOG_ALLOC_MAX_EHR_RETRIES;
    bool ehr_rotated = false;
    bool allow_ehr_rotate =
        (g_alloc_fail_streak >= EHR_ROTATE_MIN_FAIL_STREAK);
    while (!space_first_mode &&
           !simple_hash_placement &&
           exp_time != 0 &&
           ehr_retry < max_ehr_retry &&
           _log_unreclaimable_low_space((uint32_t)log_id, sz)) {
        bool reroute = EHR_try_grow_bucket(exp_time);
        if (!reroute && allow_ehr_rotate && !ehr_rotated) {
            reroute = EHR_try_rotate_bucket(exp_time);
            if (reroute) {
                ehr_rotated = true;
            }
        }
        if (!reroute) {
            break;
        }
        int32_t grown_log_id = (int32_t)EHR_get_node(exp_time, key_hash);
        if (grown_log_id >= 0 && grown_log_id < (int32_t)heap.n_log) {
            log_id = grown_log_id;
        }
        ehr_retry++;
    }

    if (_log_unreclaimable_low_space((uint32_t)log_id, sz)) {
        proc_time_fine_i now_us = _mono_us_coarse();
        int32_t alt = _fallback_log_cache_pick(log_id, sz, NULL, now_us);
        if (alt < 0) {
            alt = _find_max_remaining_log((uint32_t)log_id, sz, NULL);
            if (alt >= 0) {
                _fallback_log_cache_update(log_id, alt, now_us);
            }
        }
        if (alt >= 0) {
            log_id = alt;
        }
    }

    it = _item_alloc(sz, &log_id, false, key_hash64);
    while (it == NULL &&
           !space_first_mode &&
           !simple_hash_placement &&
           exp_time != 0 &&
           ehr_retry < max_ehr_retry) {
        bool reroute = EHR_try_grow_bucket(exp_time);
        if (!reroute && allow_ehr_rotate && !ehr_rotated) {
            reroute = EHR_try_rotate_bucket(exp_time);
            if (reroute) {
                ehr_rotated = true;
            }
        }
        if (!reroute) {
            break;
        }
        int32_t grown_log_id = (int32_t)EHR_get_node(exp_time, key_hash);
        if (grown_log_id < 0 || grown_log_id >= (int32_t)heap.n_log) {
            break;
        }
        log_id = grown_log_id;
        it = _item_alloc(sz, &log_id, false, key_hash64);
        ehr_retry++;
    }
    if (it == NULL &&
        ((!single_front &&
          heap.heap_size >= (size_t)(16ULL << 30)) ||
         _ttl_pressure_reclaim_frontdoor_open(sz)) &&
        _try_ttl_pressure_reclaim_for_new_insert(key, sz, &log_id, &it, false)) {
        _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                                ROUTE_SRC_PRESSURE_RECLAIM);
        _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
        g_last_reserved_item = it;
        g_last_reserved_hv = key_hash64;
        *it_p = it;
        return ITEM_OK;
    }

    if (it == NULL) {
        uint64_t emit = ++g_item_reserve_fail_log_emit;
        if ((emit & ((1u << 16) - 1u)) == 1u) {
            log_warn("item reservation failed (suppressed=%" PRIu64 ")",
                     emit - 1);
        }
        *it_p = NULL;
        return ITEM_ENOMEM;
    }
    _obs_record_final_route(base_log_id_obs, (uint32_t)log_id,
                            (ehr_retry != 0) ? ROUTE_SRC_ALLOC_EHR_RETRY
                                             : ROUTE_SRC_ALLOC);
    _item_define(it, key, val, olen, exp_time, (uint32_t)log_id, sz);
    g_last_reserved_item = it;
    g_last_reserved_hv = key_hash64;
    *it_p = it;

    return ITEM_OK;
}

void
item_backfill(struct item *it, const struct bstring *val)
{
    ASSERT(it != NULL);

    cc_memcpy(item_val(it) + it->vlen, val->data, val->len);
    it->vlen += (val == NULL) ? 0 : val->len;

}

item_rstatus_e
item_incr(uint64_t *vint, struct item *it, uint64_t delta)
{
    /* do not incr refcount since we have already called item_get */
    if (it->is_num) {
        *vint = *(uint64_t *)item_val(it) + delta;
    } else {
        struct bstring vstr = {.data = (char *)item_val(it), .len = it->vlen};
        if (bstring_atou64(vint, &vstr) == CC_OK) {
            it->is_num = true;
            it->vlen = sizeof(uint64_t);
            *vint = *vint + delta;
        } else {
            return ITEM_ENAN;
        }
    }

    *(uint64_t *)item_val(it) = *vint;
    return ITEM_OK;
}

item_rstatus_e
item_decr(uint64_t *vint, struct item *it, uint64_t delta)
{
    /* do not incr refcount since we have already called item_get */
    if (it->is_num) {
        if (*(uint64_t *)item_val(it) < delta) {
            *vint = 0;
        } else {
            *vint = *(uint64_t *)item_val(it) - delta;
        }
    } else {
        struct bstring vstr = {.data = (char *)item_val(it), .len = it->vlen};
        if (bstring_atou64(vint, &vstr) == CC_OK) {
            it->is_num = true;
            it->vlen = sizeof(uint64_t);
            if (*vint < delta) {
                *vint = 0;
            } else {
                *vint = *vint - delta;
            }
        } else {
            return ITEM_ENAN;
        }
    }

    *(uint64_t *)item_val(it) = *vint;
    return ITEM_OK;
}

void
item_debug_get_insert_counters(uint64_t *insert_ok, uint64_t *insert_fail)
{
#if MLOG_DEBUG_OBSERVE
    if (insert_ok != NULL) {
        *insert_ok = __atomic_load_n(&g_debug_item_insert_ok, __ATOMIC_RELAXED);
    }
    if (insert_fail != NULL) {
        *insert_fail = __atomic_load_n(&g_debug_item_insert_fail, __ATOMIC_RELAXED);
    }
#else
    if (insert_ok != NULL) {
        *insert_ok = 0;
    }
    if (insert_fail != NULL) {
        *insert_fail = 0;
    }
#endif
}

void
item_debug_get_alloc_fail_count(uint64_t *alloc_fail)
{
#if MLOG_DEBUG_OBSERVE
    if (alloc_fail != NULL) {
        *alloc_fail =
            __atomic_load_n(&g_debug_item_alloc_fail, __ATOMIC_RELAXED);
    }
#else
    if (alloc_fail != NULL) {
        *alloc_fail = 0;
    }
#endif
}

void
item_debug_get_ttl_reclaim_counters(uint64_t *reclaim_calls,
                                    uint64_t *force_calls,
                                    uint64_t *reclaimed_bytes)
{
#if MLOG_DEBUG_OBSERVE
    if (reclaim_calls != NULL) {
        *reclaim_calls =
            __atomic_load_n(&g_debug_ttl_reclaim_calls, __ATOMIC_RELAXED);
    }
    if (force_calls != NULL) {
        *force_calls =
            __atomic_load_n(&g_debug_ttl_reclaim_force_calls, __ATOMIC_RELAXED);
    }
    if (reclaimed_bytes != NULL) {
        *reclaimed_bytes =
            __atomic_load_n(&g_debug_ttl_reclaimed_bytes, __ATOMIC_RELAXED);
    }
#else
    if (reclaim_calls != NULL) {
        *reclaim_calls = 0;
    }
    if (force_calls != NULL) {
        *force_calls = 0;
    }
    if (reclaimed_bytes != NULL) {
        *reclaimed_bytes = 0;
    }
#endif
}

void
item_debug_emit_bottleneck_summary(void)
{
#if MLOG_BOTTLENECK_OBSERVE
    static const char *route_src_name[ROUTE_SRC_MAX] = {
        "primary",
        "altpick",
        "small_ehr",
        "preprobe_reclaim",
        "bestalt",
        "probe",
        "pressure_first",
        "alloc",
        "alloc_ehr",
        "postfail_reclaim",
        "pressure_reclaim",
    };
    fprintf(stderr,
            "[mlog-bottleneck] reserve=%" PRIu64
            " route_simple=%" PRIu64 " route_ehr=%" PRIu64
            " primary_hit=%" PRIu64 " primary_fail=%" PRIu64
            " alt_attempt=%" PRIu64 " alt_hit=%" PRIu64
            " probe_steps=%" PRIu64 " probe_hit=%" PRIu64
            " probe_rr_path=%" PRIu64 " probe_stride_path=%" PRIu64 "\n",
            __atomic_load_n(&g_obs_reserve_calls, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_route_simple_hash, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_route_ehr, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_primary_fast_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_primary_fast_fail, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_alt_pick_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_alt_pick_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_probe_steps, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_probe_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_probe_rr_path, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_probe_stride_path, __ATOMIC_RELAXED));
    fprintf(stderr,
            "[mlog-bottleneck] primary_fail_reason capacity=%" PRIu64
            " gc_or_reloc=%" PRIu64 " other=%" PRIu64 "\n",
            __atomic_load_n(&g_obs_primary_fail_capacity, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_primary_fail_gc_or_reloc, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_primary_fail_other, __ATOMIC_RELAXED));
    fprintf(stderr,
            "[mlog-bottleneck] alloc_calls=%" PRIu64
            " alloc_orig_hit=%" PRIu64 " alloc_expand_hit=%" PRIu64
            " fg_compact_attempt=%" PRIu64 " fg_compact_hit=%" PRIu64
            " fallback_hit=%" PRIu64 " alloc_final_fail=%" PRIu64 "\n",
            __atomic_load_n(&g_obs_item_alloc_calls, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_item_alloc_orig_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_item_alloc_expand_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_item_alloc_fg_compact_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_item_alloc_fg_compact_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_item_alloc_fallback_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_item_alloc_final_fail, __ATOMIC_RELAXED));
    fprintf(stderr,
            "[mlog-bottleneck] insert_ok=%" PRIu64
            " insert_fail=%" PRIu64 "\n",
            __atomic_load_n(&g_obs_insert_ok, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_insert_fail, __ATOMIC_RELAXED));
    fprintf(stderr,
            "[mlog-bottleneck] pressure_first_attempt=%" PRIu64
            " pressure_first_hit=%" PRIu64
            " pressure_preprobe_attempt=%" PRIu64
            " pressure_preprobe_hit=%" PRIu64
            " ttl_reclaim_attempt=%" PRIu64 " ttl_reclaim_hit=%" PRIu64
            " ttl_reclaim_skip_expand=%" PRIu64
            " ttl_reclaim_postfail_attempt=%" PRIu64
            " ttl_reclaim_postfail_hit=%" PRIu64
            " ttl_reclaim_bytes=%" PRIu64
            " ttl_reclaim_not_enough=%" PRIu64
            " ttl_reclaim_compact_pick_empty=%" PRIu64
            " ttl_reclaim_compact_cooldown_skip=%" PRIu64
            " ttl_reclaim_compact_attempt=%" PRIu64
            " ttl_reclaim_compact_success=%" PRIu64
            " ttl_reclaim_compact_reserve_fail=%" PRIu64
            " ttl_reclaim_direct_reserve_hit=%" PRIu64
            " ttl_reclaim_compact_hit=%" PRIu64
            " emergency_attempt=%" PRIu64
            " emergency_compact_attempt=%" PRIu64
            " emergency_compact_hit=%" PRIu64
            " emergency_selective_attempt=%" PRIu64
            " emergency_selective_hit=%" PRIu64
            " emergency_erase_attempt=%" PRIu64
            " emergency_erase_hit=%" PRIu64 "\n",
            __atomic_load_n(&g_obs_pressure_first_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_pressure_first_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_pressure_preprobe_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_pressure_preprobe_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_skip_expand, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_postfail_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_postfail_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_bytes, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_not_enough, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_compact_pick_empty, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_compact_cooldown_skip,
                            __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_compact_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_compact_success, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_compact_reserve_fail,
                            __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_direct_reserve_hit,
                            __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_ttl_reclaim_compact_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_compact_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_compact_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_selective_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_selective_hit, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_erase_attempt, __ATOMIC_RELAXED),
            __atomic_load_n(&g_obs_emergency_erase_hit, __ATOMIC_RELAXED));
    uint64_t reserve_total =
        __atomic_load_n(&g_obs_reserve_calls, __ATOMIC_RELAXED);
    uint64_t reroute_total = 0;
    for (uint32_t i = 0; i < ROUTE_SRC_MAX; i++) {
        reroute_total +=
            __atomic_load_n(&g_obs_route_src_reroute_hits[i], __ATOMIC_RELAXED);
    }
    fprintf(stderr, "[mlog-route] source_hits");
    for (uint32_t i = 0; i < ROUTE_SRC_MAX; i++) {
        uint64_t cnt =
            __atomic_load_n(&g_obs_route_src_hits[i], __ATOMIC_RELAXED);
        uint64_t rcnt =
            __atomic_load_n(&g_obs_route_src_reroute_hits[i], __ATOMIC_RELAXED);
        if (cnt == 0 && rcnt == 0) {
            continue;
        }
        fprintf(stderr, " %s=%" PRIu64 "(reroute=%" PRIu64 ")",
                route_src_name[i], cnt, rcnt);
    }
    fprintf(stderr, " total_reroute=%" PRIu64 "/%" PRIu64 "\n", reroute_total,
            reserve_total);

    for (uint32_t mode = 0; mode < 3; mode++) {
        uint64_t *arr = NULL;
        uint64_t overflow = 0;
        const char *label = NULL;
        if (mode == 0) {
            arr = g_obs_base_log_hits;
            overflow = __atomic_load_n(&g_obs_base_log_overflow, __ATOMIC_RELAXED);
            label = "base_top";
        } else if (mode == 1) {
            arr = g_obs_final_log_hits;
            overflow = __atomic_load_n(&g_obs_final_log_overflow, __ATOMIC_RELAXED);
            label = "final_top";
        } else {
            arr = g_obs_reroute_to_log_hits;
            overflow =
                __atomic_load_n(&g_obs_reroute_to_log_overflow, __ATOMIC_RELAXED);
            label = "reroute_to_top";
        }

        fprintf(stderr, "[mlog-route] %s", label);
        bool used[MLOG_OBS_ROUTE_MAX_LOGS];
        cc_memset(used, 0, sizeof(used));
        for (uint32_t rank = 0; rank < 8; rank++) {
            uint32_t best_log = UINT32_MAX;
            uint64_t best_cnt = 0;
            for (uint32_t i = 0; i < MLOG_OBS_ROUTE_MAX_LOGS; i++) {
                if (used[i]) {
                    continue;
                }
                uint64_t cnt = __atomic_load_n(&arr[i], __ATOMIC_RELAXED);
                if (cnt > best_cnt) {
                    best_cnt = cnt;
                    best_log = i;
                }
            }
            if (best_log == UINT32_MAX || best_cnt == 0) {
                break;
            }
            used[best_log] = true;
            fprintf(stderr, " log%u=%" PRIu64, best_log, best_cnt);
        }
        if (overflow != 0) {
            fprintf(stderr, " overflow=%" PRIu64, overflow);
        }
        fprintf(stderr, "\n");
    }
#endif
}

bool
item_delete(const struct bstring *key)
{
    uint32_t log_id;
    bool deleted = false;
    mlog_heap_rdlock();
    struct item *it = hashtable_get(key->data, key->len, &log_id, NULL);
    if (it != NULL) {
        uint32_t offset = (uint32_t)((uint8_t *)it - heap.mlogs[log_id].base);
        deleted = hashtable_delete(key);
        if (deleted) {
            if (!item_is_deleted(it)) {
                size_t sz = item_size(it->klen, it->vlen, it->olen);
                it->deleted = 1;
                mlog_log_account_delete(&heap.mlogs[log_id], (uint32_t)sz);
            }
            learnedindex_record_delete(log_id, offset, it->expiration_time,
                                       item_li_tracked(it));
        }
    }
    mlog_heap_rdunlock();
    return deleted;
}

void
item_flush(void)
{
    time_update();
    flush_at = time_proc_sec();
    log_info("all keys flushed at %" PRIu32, flush_at);

}
