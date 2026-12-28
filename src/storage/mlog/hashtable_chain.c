#include "hashtable.h"
#include "learnedindex.h"
#include "mlog.h"

#include <cc_mm.h>
#include <cc_option.h>
#define XXH_INLINE_ALL
#include <hash/xxhash.h>
#include <string.h>

#ifndef TRACE_BOX_LATENCY
#define TRACE_BOX_LATENCY 0
#endif

#if TRACE_BOX_LATENCY
#include <time.h>
enum { CHAIN_HASH_GET = 2, CHAIN_HASH_SET = 3 };
void trace_box_hash_latency_record(uint8_t kind, uint64_t latency_ns)
    __attribute__((weak));

static inline uint64_t
chain_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void
chain_record_latency(uint8_t kind, uint64_t started_ns)
{
    if (trace_box_hash_latency_record != NULL) {
        trace_box_hash_latency_record(kind, chain_now_ns() - started_ns);
    }
}
#endif

extern mlog_heapinfo_st heap;

struct chain_entry {
    struct chain_entry *next;
    uint64_t hash;
    uint32_t log_id;
    uint32_t offset;
    uint32_t klen;
    char key[];
};

static struct hash_table chain_table;
struct hash_table *hashtable = NULL;
static struct chain_entry **buckets;
static pthread_rwlock_t chain_lock = PTHREAD_RWLOCK_INITIALIZER;

static struct chain_entry **
chain_slot(uint64_t hv)
{
    return &buckets[hv & (chain_table.n_buckets - 1)];
}

static struct chain_entry **
chain_find(const char *key, uint32_t klen, uint64_t hv)
{
    struct chain_entry **slot = chain_slot(hv);
    while (*slot != NULL) {
        if ((*slot)->hash == hv && (*slot)->klen == klen &&
            memcmp((*slot)->key, key, klen) == 0) {
            break;
        }
        slot = &(*slot)->next;
    }
    return slot;
}

static struct item *
chain_item(const struct chain_entry *entry)
{
    if (entry->log_id >= heap.n_log) {
        return NULL;
    }
    struct mlog *log = &heap.mlogs[entry->log_id];
    uint8_t *base = __atomic_load_n(&log->base, __ATOMIC_ACQUIRE);
    uint32_t woff = __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
    if (base == NULL || (size_t)entry->offset + ITEM_HDR_SIZE > woff) {
        return NULL;
    }
    struct item *it = (struct item *)(base + entry->offset);
    size_t sz = item_size(it->klen, it->vlen, it->olen);
    if (sz < ITEM_HDR_SIZE || (size_t)entry->offset + sz > woff ||
        it->klen != entry->klen ||
        memcmp(item_key(it), entry->key, entry->klen) != 0) {
        return NULL;
    }
    return it;
}

static void
chain_remove(struct chain_entry **slot)
{
    struct chain_entry *old = *slot;
    *slot = old->next;
    cc_free(old);
    chain_table.n_items--;
}

void
hashtable_setup(uint32_t hash_power)
{
    if (hash_power < 1 || hash_power >= sizeof(size_t) * 8) {
        return;
    }
    memset(&chain_table, 0, sizeof(chain_table));
    chain_table.hash_power = hash_power;
    chain_table.n_buckets = (size_t)1 << hash_power;
    buckets = cc_zalloc(chain_table.n_buckets * sizeof(*buckets));
    if (buckets != NULL) hashtable = &chain_table;
}

bool
hashtable_lock_free_mode(void)
{
    return false;
}

void
hashtable_teardown(void)
{
    if (buckets == NULL) {
        return;
    }
    pthread_rwlock_wrlock(&chain_lock);
    for (size_t i = 0; i < chain_table.n_buckets; i++) {
        struct chain_entry *entry = buckets[i];
        while (entry != NULL) {
            struct chain_entry *next = entry->next;
            cc_free(entry);
            entry = next;
        }
    }
    cc_free(buckets);
    buckets = NULL;
    hashtable = NULL;
    chain_table.n_items = 0;
    pthread_rwlock_unlock(&chain_lock);
}

bool
hashtable_put_prehashed(struct item *it, uint64_t log_id, uint64_t offset,
                        uint64_t hv)
{
#if TRACE_BOX_LATENCY
    uint64_t started_ns = chain_now_ns();
#endif
    if (it == NULL || buckets == NULL || log_id >= heap.n_log) {
        return false;
    }
    const char *key = item_key(it);
    uint32_t klen = it->klen;
    pthread_rwlock_wrlock(&chain_lock);
    struct chain_entry **slot = chain_find(key, klen, hv);
    if (*slot != NULL) {
        struct chain_entry *old = *slot;
        if (old->log_id != log_id || old->offset != offset) {
            struct item *prev = chain_item(old);
            if (prev != NULL && !item_is_deleted(prev)) {
                size_t sz = item_size(prev->klen, prev->vlen, prev->olen);
                prev->deleted = 1;
                mlog_log_account_delete(&heap.mlogs[old->log_id], (uint32_t)sz);
                learnedindex_record_delete(old->log_id, old->offset,
                                           prev->expiration_time,
                                           item_li_tracked(prev));
            }
        }
        old->log_id = (uint32_t)log_id;
        old->offset = (uint32_t)offset;
        pthread_rwlock_unlock(&chain_lock);
#if TRACE_BOX_LATENCY
        chain_record_latency(CHAIN_HASH_SET, started_ns);
#endif
        return true;
    }

    struct chain_entry *entry = cc_alloc(sizeof(*entry) + klen);
    if (entry == NULL) {
        pthread_rwlock_unlock(&chain_lock);
#if TRACE_BOX_LATENCY
        chain_record_latency(CHAIN_HASH_SET, started_ns);
#endif
        return false;
    }
    entry->hash = hv;
    entry->log_id = (uint32_t)log_id;
    entry->offset = (uint32_t)offset;
    entry->klen = klen;
    memcpy(entry->key, key, klen);
    entry->next = NULL;
    *slot = entry;
    chain_table.n_items++;
    pthread_rwlock_unlock(&chain_lock);
#if TRACE_BOX_LATENCY
    chain_record_latency(CHAIN_HASH_SET, started_ns);
#endif
    return true;
}

bool
hashtable_put(struct item *it, uint64_t log_id, uint64_t offset)
{
    return it != NULL && hashtable_put_prehashed(
        it, log_id, offset, XXH64(item_key(it), it->klen, 0));
}

static struct item *
chain_get(const char *key, uint32_t klen, uint64_t hv, uint32_t *log_id,
          uint64_t *cas, bool pin_ref)
{
#if TRACE_BOX_LATENCY
    uint64_t started_ns = chain_now_ns();
#endif
    if (key == NULL || klen == 0 || buckets == NULL) {
        return NULL;
    }
    pthread_rwlock_rdlock(&chain_lock);
    struct chain_entry *entry = *chain_find(key, klen, hv);
    struct item *ret = NULL;
    if (entry != NULL && entry->log_id < heap.n_log) {
        struct mlog *log = &heap.mlogs[entry->log_id];
        if (pin_ref) {
            __atomic_add_fetch(&log->w_refcount, 1, __ATOMIC_ACQ_REL);
        }
        ret = chain_item(entry);
        if (ret != NULL) {
            if (log_id != NULL) *log_id = entry->log_id;
            if (cas != NULL) *cas = 0;
        } else if (pin_ref) {
            __atomic_sub_fetch(&log->w_refcount, 1, __ATOMIC_RELEASE);
        }
    }
    pthread_rwlock_unlock(&chain_lock);
#if TRACE_BOX_LATENCY
    chain_record_latency(CHAIN_HASH_GET, started_ns);
#endif
    return ret;
}

struct item *
hashtable_get_prehashed(const char *key, uint32_t klen, uint64_t hv,
                        uint32_t *log_id, uint64_t *cas)
{
    return chain_get(key, klen, hv, log_id, cas, false);
}

struct item *
hashtable_get(const char *key, uint32_t klen, uint32_t *log_id, uint64_t *cas)
{
    return chain_get(key, klen, XXH64(key, klen, 0), log_id, cas, false);
}

struct item *
hashtable_get_guarded_prehashed_fast(const char *key, uint32_t klen, uint64_t hv,
                                     uint32_t *log_id, uint64_t *cas)
{
    return hashtable_get_prehashed(key, klen, hv, log_id, cas);
}

struct item *
hashtable_get_guarded_prehashed(const char *key, uint32_t klen, uint64_t hv,
                                uint32_t *log_id, uint64_t *cas)
{
    return hashtable_get_prehashed(key, klen, hv, log_id, cas);
}

struct item *
hashtable_get_guarded(const char *key, uint32_t klen, uint32_t *log_id,
                      uint64_t *cas)
{
    return hashtable_get(key, klen, log_id, cas);
}

struct item *
hashtable_get_ref_prehashed(const char *key, uint32_t klen, uint64_t hv,
                            uint32_t *log_id, uint64_t *cas)
{
    return chain_get(key, klen, hv, log_id, cas, true);
}

struct item *
hashtable_get_ref(const char *key, uint32_t klen, uint32_t *log_id,
                  uint64_t *cas)
{
    return chain_get(key, klen, XXH64(key, klen, 0), log_id, cas, true);
}

bool
hashtable_delete(const struct bstring *key)
{
    if (key == NULL || key->data == NULL || buckets == NULL) return false;
    uint64_t hv = XXH64(key->data, key->len, 0);
    pthread_rwlock_wrlock(&chain_lock);
    struct chain_entry **slot = chain_find(key->data, key->len, hv);
    bool found = *slot != NULL;
    if (found) chain_remove(slot);
    pthread_rwlock_unlock(&chain_lock);
    return found;
}

bool
hashtable_evict_prehashed(const char *key, uint32_t klen, uint64_t log_id,
                          uint64_t offset, uint64_t hv)
{
    if (key == NULL || buckets == NULL) return false;
    pthread_rwlock_wrlock(&chain_lock);
    struct chain_entry **slot = chain_find(key, klen, hv);
    bool found = *slot != NULL && (*slot)->log_id == log_id &&
                 (*slot)->offset == offset;
    if (found) chain_remove(slot);
    pthread_rwlock_unlock(&chain_lock);
    return found;
}

bool
hashtable_evict(const char *key, uint32_t klen, uint64_t log_id,
                uint64_t offset)
{
    return hashtable_evict_prehashed(key, klen, log_id, offset,
                                    XXH64(key, klen, 0));
}

bool
hashtable_relink_it(const char *key, uint32_t klen, uint64_t old_log,
                    uint64_t old_offset, uint64_t new_log, uint64_t new_offset)
{
    if (key == NULL || buckets == NULL) return false;
    uint64_t hv = XXH64(key, klen, 0);
    pthread_rwlock_wrlock(&chain_lock);
    struct chain_entry *entry = *chain_find(key, klen, hv);
    bool changed = entry != NULL && entry->log_id == old_log &&
                   entry->offset == old_offset;
    if (changed) {
        entry->log_id = (uint32_t)new_log;
        entry->offset = (uint32_t)new_offset;
    }
    pthread_rwlock_unlock(&chain_lock);
    return changed;
}

bool
hashtable_relink_or_insert_it(const char *key, uint32_t klen,
                              uint64_t old_log, uint64_t old_offset,
                              uint64_t new_log, uint64_t new_offset)
{
    if (key == NULL || buckets == NULL) return false;
    uint64_t hv = XXH64(key, klen, 0);
    pthread_rwlock_wrlock(&chain_lock);
    struct chain_entry **slot = chain_find(key, klen, hv);
    if (*slot != NULL) {
        bool changed = (*slot)->log_id == old_log &&
                       (*slot)->offset == old_offset;
        if (changed) {
            (*slot)->log_id = (uint32_t)new_log;
            (*slot)->offset = (uint32_t)new_offset;
        }
        pthread_rwlock_unlock(&chain_lock);
        return changed;
    }
    struct chain_entry *entry = cc_alloc(sizeof(*entry) + klen);
    if (entry == NULL) {
        pthread_rwlock_unlock(&chain_lock);
        return false;
    }
    entry->hash = hv;
    entry->log_id = (uint32_t)new_log;
    entry->offset = (uint32_t)new_offset;
    entry->klen = klen;
    memcpy(entry->key, key, klen);
    entry->next = NULL;
    *slot = entry;
    chain_table.n_items++;
    pthread_rwlock_unlock(&chain_lock);
    return true;
}

bool
hashtable_pressure_hot_recent_hash(uint64_t hv)
{
    (void)hv;
    return false;
}

static size_t
chain_reclaim_pass(size_t need_bytes, proc_time_i now, proc_time_i cutoff)
{
    if (need_bytes == 0 || buckets == NULL) return 0;
    static size_t cursor;
    size_t budget = need_bytes / 512;
    if (budget < (size_t)(1u << 16)) budget = (size_t)(1u << 16);
    if (budget > (size_t)(1u << 20)) budget = (size_t)(1u << 20);
    if (budget > chain_table.n_buckets) budget = chain_table.n_buckets;
    size_t reclaimed = 0;
    bool need_heap_lock = !mlog_heap_rdlock_is_held();
    if (need_heap_lock) mlog_heap_rdlock();
    pthread_rwlock_wrlock(&chain_lock);
    size_t start = cursor % chain_table.n_buckets;
    cursor = (cursor + budget) % chain_table.n_buckets;
    for (size_t step = 0; step < budget && reclaimed < need_bytes; step++) {
        size_t i = (start + step) % chain_table.n_buckets;
        struct chain_entry **slot = &buckets[i];
        while (*slot != NULL && reclaimed < need_bytes) {
            struct chain_entry *entry = *slot;
            struct item *it = chain_item(entry);
            if (it == NULL || item_is_deleted(it)) {
                chain_remove(slot);
                continue;
            }
            if (it->expiration_time != 0 &&
                (item_is_expired(it, now) ||
                 (cutoff > now && it->expiration_time <= (uint32_t)cutoff))) {
                size_t sz = item_size(it->klen, it->vlen, it->olen);
                it->deleted = 1;
                mlog_log_account_delete(&heap.mlogs[entry->log_id], (uint32_t)sz);
                learnedindex_record_delete(entry->log_id, entry->offset,
                                           it->expiration_time,
                                           item_li_tracked(it));
                reclaimed += sz;
                chain_remove(slot);
                continue;
            }
            slot = &entry->next;
        }
    }
    pthread_rwlock_unlock(&chain_lock);
    if (need_heap_lock) mlog_heap_rdunlock();
    return reclaimed;
}

size_t
hashtable_reclaim_ttl_pressure(size_t need_bytes)
{
    proc_time_i now = time_proc_sec();
    size_t reclaimed = chain_reclaim_pass(need_bytes, now, now);
    const uint32_t windows[] = {60u, 300u, 900u};
    for (size_t i = 0; i < sizeof(windows) / sizeof(windows[0]) &&
                       reclaimed < need_bytes; i++) {
        proc_time_i cutoff = now > INT32_MAX - (proc_time_i)windows[i] ?
            INT32_MAX : now + (proc_time_i)windows[i];
        reclaimed += chain_reclaim_pass(need_bytes - reclaimed, now, cutoff);
    }
    return reclaimed;
}

size_t
hashtable_reclaim_ttl_pressure_force(size_t need_bytes)
{
    proc_time_i now = time_proc_sec();
    size_t reclaimed = chain_reclaim_pass(need_bytes, now, now);
    const uint32_t windows[] = {600u, 1800u};
    for (size_t i = 0; i < sizeof(windows) / sizeof(windows[0]) &&
                       reclaimed < need_bytes; i++) {
        proc_time_i cutoff = now > INT32_MAX - (proc_time_i)windows[i] ?
            INT32_MAX : now + (proc_time_i)windows[i];
        reclaimed += chain_reclaim_pass(need_bytes - reclaimed, now, cutoff);
    }
    if (reclaimed < need_bytes) {
        reclaimed += chain_reclaim_pass(need_bytes - reclaimed, now, INT32_MAX);
    }
    return reclaimed;
}

void
hashtable_stat(int *item_cnt_ptr)
{
    if (item_cnt_ptr == NULL) return;
    pthread_rwlock_rdlock(&chain_lock);
    *item_cnt_ptr = (int)chain_table.n_items;
    pthread_rwlock_unlock(&chain_lock);
}

void
verify_hashtable(void)
{
}
