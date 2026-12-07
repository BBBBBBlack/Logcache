#ifndef __H_STORAGE_MLOG_HASHTABLE__
#define __H_STORAGE_MLOG_HASHTABLE__

/* Cuckoo hashing */

#include "item.h"
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
#define MLOG_ALIGNAS alignas
#else
#define MLOG_ALIGNAS _Alignas
#endif

struct hashtable_entry {
    MLOG_ALIGNAS(16) __uint128_t packed;
};

struct hash_table {
    struct hashtable_entry *table;
    size_t n_buckets;
    size_t n_items;
    uint32_t hash_power;
    pthread_mutex_t *bucket_locks;
    size_t n_locks;
    size_t lock_mask;
};

void
hashtable_setup(const uint32_t hash_power);

bool
hashtable_lock_free_mode(void);

void
hashtable_teardown(void);

bool
hashtable_put(struct item *it, uint64_t log_id, uint64_t offset);

bool
hashtable_put_prehashed(struct item *it, uint64_t log_id, uint64_t offset,
        uint64_t hv);

bool
hashtable_delete(const struct bstring *key);

/*
 * delete the hashtable entry of to this item and all entries
 * of older versions of this item
 */
bool
hashtable_evict(const char *oit_key, uint32_t oit_klen, uint64_t log_id,
        uint64_t offset);

bool
hashtable_evict_prehashed(const char *oit_key, uint32_t oit_klen,
        uint64_t log_id, uint64_t offset, uint64_t hv);

struct item *
hashtable_get(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas);

struct item *
hashtable_get_prehashed(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas);

/*
 * Guarded get fast path: caller guarantees fast-reader guard is already held.
 * Used to avoid redundant guard-state checks on the hottest single-thread read
 * path while retaining GC safety.
 */
struct item *
hashtable_get_guarded(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas);

struct item *
hashtable_get_guarded_prehashed(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas);

/* Caller must already hold fast-reader guard and provide a prehashed key. */
struct item *
hashtable_get_guarded_prehashed_fast(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas);

/* lock-free fast path helper: return with one ref pin held on success */
struct item *
hashtable_get_ref(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas);

struct item *
hashtable_get_ref_prehashed(const char *key, uint32_t klen, uint64_t hv,
        uint32_t *log_id, uint64_t *cas);

bool
hashtable_relink_it(const char *oit_key, uint32_t oit_klen,
        uint64_t old_log_id, uint64_t old_offset,
        uint64_t new_log_id, uint64_t new_offset);

bool
hashtable_relink_or_insert_it(const char *oit_key, uint32_t oit_klen,
        uint64_t old_log_id, uint64_t old_offset,
        uint64_t new_log_id, uint64_t new_offset);

bool
hashtable_pressure_hot_recent_hash(uint64_t hv);

/*
 * Reclaim items under memory pressure:
 * 1) reclaim expired entries first;
 * 2) if no expired live entries are found, reclaim near-expiry live entries;
 * 3) near-expiry reclaim prefers cold (not recently accessed) entries first.
 *
 * Returns accounted reclaimed bytes.
 */
size_t
hashtable_reclaim_ttl_pressure(size_t need_bytes);

/*
 * Deep pressure reclaim for sustained allocation failures. This path can evict
 * farther-from-expiry TTL objects (cold-first, then general) to recover space.
 * Returns accounted reclaimed bytes.
 */
size_t
hashtable_reclaim_ttl_pressure_force(size_t need_bytes);

/* internal functions */
void
hashtable_stat(int *item_cnt_ptr);

void
verify_hashtable(void);

#ifdef __cplusplus
}
#endif

#endif // __H_STORAGE_MLOG_HASHTABLE__
