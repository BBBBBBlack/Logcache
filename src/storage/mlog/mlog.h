#ifndef __H_STORAGE_MLOG_MLOG__
#define __H_STORAGE_MLOG_MLOG__

#include "item.h"
#include "constant.h"
#include "ehr.h"
#include "hashtable.h"
#include <pthread.h>

#include <cc_define.h>
#include <cc_itt.h>
#include <time/time.h>

#ifndef METRIC_TYPE_UINT64
#define METRIC_TYPE_UINT64 METRIC_COUNTER
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mlog {
    uint32_t mlog_id;

    uint8_t *base;          /* address where log data starts */
    uint32_t write_offset;  /* current write pos */
    uint32_t live_bytes;    /* the number of live bytes, smaller than log_size */
    uint32_t n_live_items;    /* live items in the log */
    uint32_t total_bytes;   /* total used bytes, including delete bytes */
    uint32_t n_total_items; /* total items in the log */

    uint16_t w_refcount;    /* # concurrent reads */
    uint16_t r_refcount;    /* # concurrent writes, >0 means the log GC should
                             have contention with writes.*/
    proc_time_i create_at;
    proc_time_i garbage_collection_at;
    proc_time_i last_emergency_gc_at;
    proc_time_i last_no_benefit_gc_at;
    proc_time_i last_expansion_at[2];
    uint32_t gc_cursor;
    uint32_t gc_stop_offset;
    uint32_t gc_moved_items;
    uint32_t gc_deleted_items;

    uint8_t accessible; /* indicate the log is being GC */
    uint8_t evictable;  /* indicate the log has been GCed */
    uint8_t gc_in_progress; /* GC in progress */
    uint8_t gc_relocating;  /* entries may point to backup offsets */
    uint8_t base_relocating; /* log->base is being realloc/swapped */

    pthread_rwlock_t rwlock; /* read & write lock for concurrent reads and exclusive write */
};

static inline uint32_t
mlog_atomic_sub_u32_clamp(uint32_t *ptr, uint32_t delta)
{
    uint32_t cur = __atomic_load_n(ptr, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t next = (cur > delta) ? (cur - delta) : 0u;
        if (__atomic_compare_exchange_n(ptr, &cur, next, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return next;
        }
    }
}

static inline void
mlog_log_account_delete(struct mlog *log, uint32_t item_sz)
{
    if (log == NULL) {
        return;
    }
    (void)mlog_atomic_sub_u32_clamp(&log->n_live_items, 1u);
    (void)mlog_atomic_sub_u32_clamp(&log->live_bytes, item_sz);
}

typedef struct mlog_heapinfo {
    struct mlog          *mlogs;          /* log headers */
    struct mlog          *backup_mlog;    /* backup log for GC (background only) */

    uint32_t            mlog_in_GC;      /* the logid in GC */
    uint32_t            n_log;          /* number of logs */
    size_t              heap_size;      /* total memory it used */

    char                *poolpath;
    char                *poolname;
    struct datapool     *pool;

    proc_time_i         time_started;

    pthread_mutex_t     mtx;
} mlog_heapinfo_st;

#define MLOG_OPTION(ACTION)                                                                 \
    ACTION(mlog_number,       OPTION_TYPE_UINT, MLOG_NUMBER,        "Number of Mlog shards / instances"             ) \
    ACTION(mlog_heap_mem,     OPTION_TYPE_UINT, MLOG_MEM,           "Max heap memory for mlog (bytes)"              ) \
    ACTION(datapool,          OPTION_TYPE_STR,  MLOG_DATAPOOL,      "Path to datapool"                               ) \
    ACTION(datapool_name,     OPTION_TYPE_STR,  MLOG_DATAPOOL_NAME, "Name of the datapool"                           ) \
    ACTION(mlog_evict_opt,    OPTION_TYPE_UINT, MLOG_EVICT_OPT,     "Eviction strategy of mlog"                      ) \
    ACTION(mlog_use_cas,      OPTION_TYPE_BOOL, MLOG_USE_CAS,       "Whether to use CAS"                             ) \
    ACTION(mlog_n_max_gc,     OPTION_TYPE_UINT, MLOG_N_MAX_GC,      "Max number of GC operations allowed"            ) \
    ACTION(mlog_gc_item_threshold, OPTION_TYPE_UINT, LOG_GC_ITEM_THRESHOLD, "Min expired+deleted items to enqueue GC") \
    ACTION(mlog_gc_emergency_min_interval, OPTION_TYPE_UINT, LOG_GC_EMERGENCY_MIN_INTERVAL, "Min seconds between emergency GC scheduling") \
    ACTION(mlog_gc_no_benefit_interval, OPTION_TYPE_UINT, LOG_GC_NO_BENEFIT_INTERVAL, "Suppress GC if last GC deleted nothing") \
    ACTION(mlog_gc_nb_deleted_threshold, OPTION_TYPE_UINT, LOG_GC_NO_BENEFIT_DELETED_THRESHOLD, "Treat deleted<=threshold as no-benefit GC") \
    ACTION(mlog_gc_round_max_logs, OPTION_TYPE_UINT, LOG_GC_ROUND_MAX_LOGS, "Max logs GC thread processes in one continuous round") \
    ACTION(mlog_gc_round_max_seconds, OPTION_TYPE_UINT, LOG_GC_ROUND_MAX_SECONDS, "Max seconds GC thread runs continuously before yielding") \
    ACTION(mlog_gc_profile_interval, OPTION_TYPE_UINT, LOG_GC_PROFILE_INTERVAL, "Seconds between GC heartbeat logs (0 disables)") \
    ACTION(mlog_li_run_interval, OPTION_TYPE_UINT, LOG_LI_RUN_INTERVAL, "Seconds between learned-index GC candidate scans") \
    ACTION(hash_power,        OPTION_TYPE_UINT, HASH_POWER,         "Power of mlog hash table"                       ) \
    ACTION(n_thread,          OPTION_TYPE_UINT, N_THREAD,           "Number of threads"                              )

typedef struct {
    MLOG_OPTION(OPTION_DECLARE)
} mlog_options_st;

#define MLOG_METRIC(ACTION)                                                               \
    ACTION(mlog_get,             METRIC_TYPE_UINT64, "Number of get operations")       \
    ACTION(mlog_get_ex,          METRIC_TYPE_UINT64, "Number of get exceptions")       \
    ACTION(mlog_return,          METRIC_TYPE_UINT64, "Number of mlog return events")   \
    ACTION(mlog_evict,           METRIC_TYPE_UINT64, "Number of evictions")            \
    ACTION(mlog_evict_retry,     METRIC_TYPE_UINT64, "Number of eviction retries")     \
    ACTION(mlog_evict_ex,        METRIC_TYPE_UINT64, "Eviction-related exceptions")    \
    ACTION(mlog_get_miss_hash,   METRIC_TYPE_UINT64, "Get misses: not found in hash")  \
    ACTION(mlog_get_miss_exp,    METRIC_TYPE_UINT64, "Get misses: expired")            \
    ACTION(mlog_get_miss_del,    METRIC_TYPE_UINT64, "Get misses: deleted")            \
    ACTION(mlog_get_miss_inacc,  METRIC_TYPE_UINT64, "Get misses: log inaccessible")  \
    ACTION(item_curr,            METRIC_TYPE_UINT64, "Current items")                  \
    ACTION(item_curr_bytes,      METRIC_TYPE_UINT64, "Current item bytes")             \
    ACTION(item_alloc,           METRIC_TYPE_UINT64, "Items allocated")                \
    ACTION(item_alloc_ex,        METRIC_TYPE_UINT64, "Item allocation exceptions")     \
    ACTION(hash_lookup,          METRIC_TYPE_UINT64, "Hash table lookups")             \
    ACTION(hash_insert,          METRIC_TYPE_UINT64, "Hash table inserts")             \
    ACTION(hash_remove,          METRIC_TYPE_UINT64, "Hash table removes")             \
    ACTION(hash_remove_it,       METRIC_TYPE_UINT64, "Hash remove item calls")         \
    ACTION(hash_evict,           METRIC_TYPE_UINT64, "Hash evictions")                 \
    ACTION(hash_bucket_alloc,    METRIC_TYPE_UINT64, "Hash bucket allocations")        \
    ACTION(hash_relink,          METRIC_TYPE_UINT64, "Hash bucket relinks")            \
    ACTION(hash_tag_collision,   METRIC_TYPE_UINT64, "Hash tag collisions")


typedef struct {
    MLOG_METRIC(METRIC_DECLARE)
} mlog_metrics_st;

#define PRETTL_MLOG_METRIC(ACTION)                                                           \
    ACTION(item_curr,         METRIC_TYPE_UINT64, "Current number of items")              \
    ACTION(item_update,       METRIC_TYPE_UINT64, "Number of updated items")              \
    ACTION(item_del,          METRIC_TYPE_UINT64, "Number of deleted items")              \
    ACTION(item_curr_bytes,   METRIC_TYPE_UINT64, "Current bytes of items")               \
    ACTION(item_update_bytes, METRIC_TYPE_UINT64, "Total updated item bytes")             \
    ACTION(item_del_bytes,    METRIC_TYPE_UINT64, "Total deleted item bytes")             \
    ACTION(mlog_curr,         METRIC_TYPE_UINT64, "Current number of mlog segments")

typedef struct {
    PRETTL_MLOG_METRIC(METRIC_DECLARE)
} mlog_perttl_metrics_st;

void
mlog_setup(mlog_options_st *options, mlog_metrics_st *metrics);

bool
mlog_effective_no_gc_fast(void);

bool
mlog_fast_reader_guard_enabled(void);

void
mlog_fast_reader_guard_enter(void);

void
mlog_fast_reader_guard_leave(void);

uint32_t
mlog_fast_reader_guard_count(void);

void
mlog_teardown(void);

void
mlog_debug_emit_gc_summary(void);

void
mlog_heap_rdlock(void);

void
mlog_heap_rdunlock(void);

bool
mlog_heap_tryrdlock(void);

bool
mlog_heap_rdlock_is_held(void);

void
mlog_base_guard_lock(void);

void
mlog_base_guard_unlock(void);

void
mlog_heap_wrlock(void);

void
mlog_heap_wrunlock(void);

size_t
mlog_log_capacity(uint32_t log_id);

const size_t *
mlog_log_capacity_array(void);

uint8_t *
mlog_backup_base(void);

size_t
mlog_backup_capacity(void);

bool
mlog_heap_can_expand(size_t need_sz);

/*
    expand when the size of log is not enough
*/
bool
log_expansion(uint32_t log_id);

bool
log_expand_by_size(uint32_t log_id, size_t need_sz);

/*
    shrink the space when allocating to much space to the log
*/
bool log_shrinkage(uint32_t log_id);

bool
log_is_accessible(uint32_t log_id);

struct item*
log_reserve_item(uint32_t log_id, size_t sz);

struct item*
log_reserve_item_fast(uint32_t log_id, size_t sz);

struct mlog*
get_log_data_start(uint32_t log_id);

int32_t
log_id_from_item(const struct item *it);

bool
erase_all_item_on_log(uint32_t log_id);

bool
erase_all_item_on_log_try(uint32_t log_id);

bool
erase_all_item_on_log_quick(uint32_t log_id, uint32_t wait_us);

bool
compact_all_item_on_log_quick(uint32_t log_id, uint32_t wait_us);

bool
compact_item_on_log_for_insert_quick(uint32_t log_id, size_t need_sz,
                                     uint32_t wait_us,
                                     bool allow_ttl_evict);

void
garbage_collection(uint32_t log_id);

bool
mlog_gc_backup_can_fit(uint32_t log_id);

bool
mlog_gc_backup_can_fit_quick(uint32_t log_id);

#ifdef __cplusplus
}
#endif

#endif //__H_STORAGE_MLOG_MLOG__
