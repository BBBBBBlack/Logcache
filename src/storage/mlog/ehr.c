#include "ehr.h"
#include "mlog.h"
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#include <pthread.h>
#include <inttypes.h>
#include <string.h>
#include <cc_mm.h>
#include <cc_util.h>

#define XXH_INLINE_ALL
#include <hash/xxhash.h>

extern mlog_heapinfo_st heap;

// extern struct ring ehr;

static struct ring EHR;

struct ehr_bucket_entry {
    uint64_t bucket;
    uint8_t  k;
    uint8_t  rotate_seed;
    uint8_t  pressure_bias;
    uint8_t  n_logs;
    uint32_t logs[EHR_BUCKET_SPLIT_MAX];
    uint8_t  in_use;
};

static struct ehr_bucket_entry *bucket_map;
static pthread_rwlock_t bucket_rwlock = PTHREAD_RWLOCK_INITIALIZER;
/*
 * Incremented whenever a bucket split factor changes; readers use this to
 * validate thread-local cached routing state without taking bucket lock.
 */
static uint64_t bucket_map_epoch = 1;
static pthread_once_t ehr_env_once = PTHREAD_ONCE_INIT;
static uint8_t ehr_fixed_k = 0;
static bool ehr_disable_grow = false;
static bool ehr_disable_rotate = false;

#define EHR_BUCKET_CONTIGUOUS_HEAP_MAX ((size_t)(8ULL << 30))
#define EHR_BUCKET_CONTIGUOUS_BIAS_MIN 4u
#define EHR_BUCKET_GROW_BIAS_STEP 4u
#define EHR_BUCKET_ROTATE_BIAS_STEP 2u
#define EHR_BUCKET_BIAS_MAX 32u
#define EHR_TLS_ROUTE_CACHE_SLOTS 8u
#define EHR_DEBUG_BUCKET_CREATE 0
#define EHR_DEBUG_ROUTE 0

static void
_ehr_load_env(void)
{
    const char *fixed_k_env = getenv("SEGCACHE_EHR_FIXED_K");
    if (fixed_k_env != NULL && *fixed_k_env != '\0') {
        char *end = NULL;
        unsigned long parsed = strtoul(fixed_k_env, &end, 10);
        if (end != fixed_k_env && end != NULL && *end == '\0' && parsed > 0UL) {
            if (parsed > (unsigned long)EHR_BUCKET_SPLIT_MAX) {
                parsed = (unsigned long)EHR_BUCKET_SPLIT_MAX;
            }
            ehr_fixed_k = (uint8_t)parsed;
        }
    }

    const char *disable_grow_env = getenv("SEGCACHE_EHR_DISABLE_GROW");
    if (disable_grow_env != NULL && *disable_grow_env != '\0' &&
        strcmp(disable_grow_env, "0") != 0) {
        ehr_disable_grow = true;
    }

    const char *disable_rotate_env = getenv("SEGCACHE_EHR_DISABLE_ROTATE");
    if (disable_rotate_env != NULL && *disable_rotate_env != '\0' &&
        strcmp(disable_rotate_env, "0") != 0) {
        ehr_disable_rotate = true;
    }
}

static inline void
_ehr_env_maybe_init(void)
{
    pthread_once(&ehr_env_once, _ehr_load_env);
}

static inline uint32_t
_gcd_u32(uint32_t a, uint32_t b)
{
    while (b != 0) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static inline uint8_t
_ehr_bucket_max_k(void)
{
    _ehr_env_maybe_init();

    if (ehr_fixed_k != 0) {
        uint8_t fixed_k = ehr_fixed_k;
        if (EHR.nnodes != 0 && fixed_k > EHR.nnodes) {
            fixed_k = (uint8_t)EHR.nnodes;
        }
        if (fixed_k == 0) {
            fixed_k = 1;
        }
        return fixed_k;
    }

    uint8_t max_k = (EHR.nnodes < EHR_BUCKET_SPLIT_MAX)
                        ? (uint8_t)EHR.nnodes
                        : (uint8_t)EHR_BUCKET_SPLIT_MAX;
    if (heap.heap_size <= (size_t)(1ULL << 30) && max_k > 2u) {
        max_k = 2u;
    } else if (heap.heap_size <= (size_t)(8ULL << 30) && max_k > 6u) {
        max_k = 6u;
    }
    if (max_k == 0) {
        max_k = 1;
    }
    return max_k;
}

static inline void
_bucket_refresh_logs(struct ehr_bucket_entry *entry)
{
    if (entry == NULL || EHR.nnodes == 0) {
        return;
    }

    uint8_t max_k = _ehr_bucket_max_k();
    uint8_t want = entry->k;
    if (want > max_k) {
        want = max_k;
    }
    if (want == 0) {
        want = 1;
    }

    bool use_contiguous =
        heap.heap_size <= EHR_BUCKET_CONTIGUOUS_HEAP_MAX &&
        want > 1 &&
        entry->pressure_bias >= EHR_BUCKET_CONTIGUOUS_BIAS_MIN;

    uint8_t n_candidates = 0;
    uint32_t ring_len = EHR.nnodes * EHR.n_virtualnodes;
    if (use_contiguous) {
        /*
         * Formula mode:
         *   l = (lbase + (hk mod kb)) mod N
         * Bucket keeps a contiguous candidate set [lbase, lbase+kb).
         */
        uint64_t mix = entry->bucket ^
            ((uint64_t)entry->rotate_seed * 0x9E3779B97F4A7C15ULL);
        uint32_t base = ehr_xxhash(mix) % EHR.nnodes;
        for (uint8_t i = 0; i < want; i++) {
            entry->logs[n_candidates++] = (base + i) % EHR.nnodes;
        }
    } else if (EHR.ritem == NULL || ring_len == 0) {
        uint32_t base = ehr_xxhash(entry->bucket) % EHR.nnodes;
        for (uint8_t i = 0; i < want; i++) {
            entry->logs[n_candidates++] = (base + i) % EHR.nnodes;
        }
    } else {
        uint64_t mix = entry->bucket ^
            ((uint64_t)entry->rotate_seed * 0x9E3779B97F4A7C15ULL);
        uint32_t start_hv = ehr_xxhash(mix);
        uint32_t left = 0;
        uint32_t right = ring_len;
        while (left < right) {
            uint32_t mid = left + ((right - left) >> 1);
            if (EHR.ritem[mid].hvalue <= start_hv) {
                left = mid + 1;
            } else {
                right = mid;
            }
        }
        uint32_t start_idx = (left < ring_len) ? left : 0;
        uint32_t stride = 1;
        if (ring_len > 1 && heap.heap_size > (size_t)(8ULL << 30)) {
            stride = (ehr_xxhash(mix ^ 0x85EBCA6BULL) % (ring_len - 1)) + 1;
            if (_gcd_u32(stride, ring_len) != 1u) {
                for (uint32_t i = 0; i < ring_len; i++) {
                    uint32_t cand = stride + i;
                    if (cand >= ring_len) {
                        cand -= ring_len;
                    }
                    if (cand == 0) {
                        continue;
                    }
                    if (_gcd_u32(cand, ring_len) == 1u) {
                        stride = cand;
                        break;
                    }
                }
            }
        }
        for (uint32_t i = 0; i < ring_len && n_candidates < want; i++) {
            uint64_t offset = (uint64_t)i * (uint64_t)stride;
            uint32_t idx = (start_idx + (uint32_t)(offset % ring_len)) % ring_len;
            uint32_t log_id = EHR.ritem[idx].parent_id;
            if (log_id >= EHR.nnodes) {
                continue;
            }
            bool seen = false;
            for (uint8_t j = 0; j < n_candidates; j++) {
                if (entry->logs[j] == log_id) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                entry->logs[n_candidates++] = log_id;
            }
        }
    }
    if (n_candidates == 0) {
        entry->logs[0] = ehr_xxhash(entry->bucket) % EHR.nnodes;
        n_candidates = 1;
    }
    entry->n_logs = n_candidates;
}

static inline uint8_t
_ehr_bucket_init_k(void)
{
    _ehr_env_maybe_init();
    if (ehr_fixed_k != 0) {
        return _ehr_bucket_max_k();
    }

    uint8_t init_k = 1;
    bool constrained_heap = (heap.heap_size <= (size_t)(8ULL << 30));
    if (constrained_heap) {
        if (heap.heap_size >= (size_t)(2ULL << 30) &&
            EHR.nnodes >= 16) {
            init_k = 4;
        } else if (EHR.nnodes >= 8) {
            init_k = 2;
        }
    } else {
        if (heap.heap_size >= (size_t)(32ULL << 30)) {
            if (EHR.nnodes >= 24) {
                init_k = 12;
            } else if (EHR.nnodes >= 16) {
                init_k = 10;
            } else if (EHR.nnodes >= 12) {
                init_k = 8;
            } else if (EHR.nnodes >= 8) {
                init_k = 6;
            } else if (EHR.nnodes >= 4) {
                init_k = 2;
            }
        } else if (EHR.nnodes >= 12) {
            init_k = 6;
        } else if (EHR.nnodes >= 8) {
            init_k = 4;
        } else if (EHR.nnodes >= 4) {
            init_k = 2;
        }
    }
    if (init_k > EHR_BUCKET_SPLIT_MAX) {
        init_k = EHR_BUCKET_SPLIT_MAX;
    }
    if (EHR.nnodes != 0 && init_k > EHR.nnodes) {
        init_k = (uint8_t)EHR.nnodes;
    }
    if (init_k == 0) {
        init_k = 1;
    }
    return init_k;
}

static inline uint8_t
_ehr_fill_default_candidates(uint64_t bucket, uint32_t nnodes, uint32_t *out)
{
    if (nnodes == 0 || out == NULL) {
        return 0;
    }

    uint8_t k = _ehr_bucket_init_k();
    if (k > EHR_BUCKET_SPLIT_MAX) {
        k = EHR_BUCKET_SPLIT_MAX;
    }
    if (k > nnodes) {
        k = (uint8_t)nnodes;
    }
    if (k == 0) {
        k = 1;
    }

    uint32_t base = ehr_xxhash(bucket) % nnodes;
    for (uint8_t i = 0; i < k; i++) {
        out[i] = (base + i) % nnodes;
    }
    return k;
}

static int
compare(const void *a, const void *b)
{
    struct ring_item *A = (struct ring_item *) a;
    struct ring_item *B = (struct ring_item *) b;

    if (A->hvalue < B->hvalue) {
        return -1;
    }
    if (A->hvalue > B->hvalue) {
        return 1;
    }
    return 0;
}

// 查找上界的函数
uint32_t upper_bound(uint32_t target) {
    int left = 0;
    int right = EHR.nnodes * EHR.n_virtualnodes;

    if(EHR.ritem[right - 1].parent_id < target)
        return EHR.ritem[left].parent_id;

    while (left < right) {
        int mid = left + (right - left) / 2;

        if (EHR.ritem[mid].hvalue <= target) {
            left = mid + 1;
        } else {
            right = mid;
        }
    }
    return EHR.ritem[left].parent_id;
}

uint32_t ehr_hash(const uint64_t akey)
{
    return (akey % HASHRING_LENGTH) & 0xFFFFFFFF;
}

uint32_t ehr_hash2(const uint64_t akey) {
    uint64_t key = akey;
    key = (~key) + (key << 21);
    key = key ^ (key >> 24);
    key = (key + (key << 3)) + (key << 8);
    key = key ^ (key >> 14);
    key = (key + (key << 2)) + (key << 4);
    key = key ^ (key >> 28);
    key = key + (key << 31);
    return (uint32_t)(key % HASHRING_LENGTH) & 0xFFFFFFFF;
}

uint32_t ehr_xxhash(const uint64_t key) {
    return (XXH32(&key, sizeof(uint32_t), 0) % HASHRING_LENGTH ) & 0xFFFFFFFF;
}

static struct ehr_bucket_entry *
_bucket_lookup(uint64_t bucket, bool create)
{
    if (bucket_map == NULL || EHR_BUCKET_MAP_SIZE == 0) {
        return NULL;
    }

    uint32_t idx = ehr_xxhash(bucket) % EHR_BUCKET_MAP_SIZE;
    for (uint32_t i = 0; i < EHR_BUCKET_MAP_SIZE; i++) {
        struct ehr_bucket_entry *entry = &bucket_map[idx];
        if (!entry->in_use) {
            if (!create) {
                return NULL;
            }
            entry->in_use = 1;
            entry->bucket = bucket;
            entry->k = _ehr_bucket_init_k();
            entry->rotate_seed = 0;
            entry->pressure_bias = 0;
            entry->n_logs = 0;
            _bucket_refresh_logs(entry);
#if EHR_DEBUG_BUCKET_CREATE
            fprintf(stderr,
                    "[ehr-debug] bucket=%" PRIu64 " k=%u n_logs=%u"
                    " logs=[%u,%u,%u,%u]\n",
                    bucket,
                    (unsigned)entry->k,
                    (unsigned)entry->n_logs,
                    (entry->n_logs > 0) ? entry->logs[0] : UINT32_MAX,
                    (entry->n_logs > 1) ? entry->logs[1] : UINT32_MAX,
                    (entry->n_logs > 2) ? entry->logs[2] : UINT32_MAX,
                    (entry->n_logs > 3) ? entry->logs[3] : UINT32_MAX);
#endif
            return entry;
        }
        if (entry->bucket == bucket) {
            return entry;
        }
        idx = (idx + 1) % EHR_BUCKET_MAP_SIZE;
    }
    return NULL;
}

void EHR_setup()
{
    EHR.n_virtualnodes = VIRTUAL_NODE_NUM;
    EHR.nnodes = heap.n_log;
    if (EHR.nnodes == 0) {
        EHR.nnodes = MLOG_NUMBER;
    }

    // printf("number of virtualnodes = %d\n", EHR.n_virtualnodes);
    assert(EHR.n_virtualnodes != 0);

    uint32_t ehrlen;
    struct ring_item *rtmp;
    struct ring_item *tmp;
    
    ehrlen = EHR.n_virtualnodes * EHR.nnodes;
    EHR.ritem = (struct ring_item *)cc_alloc(ehrlen * sizeof(struct ring_item));

    for(uint32_t i = 0; i < EHR.nnodes; i ++) {
        uint32_t log_id = i;
        for(uint32_t j = 0; j < EHR.n_virtualnodes; j ++) {
            uint32_t virtualid = (log_id << 8) | j;  // move 2 bits to contact i, namely n_virtualnode < 4
            ((EHR.ritem)[i * EHR.n_virtualnodes + j]).hvalue = ehr_xxhash(virtualid);
            ((EHR.ritem)[i * EHR.n_virtualnodes + j]).parent_id = log_id;
        }
    }

    qsort(EHR.ritem, ehrlen, sizeof(struct ring_item), compare);

    if (bucket_map == NULL) {
        bucket_map = (struct ehr_bucket_entry *)cc_alloc(
                EHR_BUCKET_MAP_SIZE * sizeof(struct ehr_bucket_entry));
        if (bucket_map != NULL) {
            cc_memset(bucket_map, 0,
                      EHR_BUCKET_MAP_SIZE * sizeof(struct ehr_bucket_entry));
        }
    }
    __atomic_store_n(&bucket_map_epoch, 1, __ATOMIC_RELAXED);
}

void EHR_add_node(const uint32_t log_id)
{
    // printf("number of virtualnodes = %d\n", EHR.n_virtualnodes);
    assert(EHR.n_virtualnodes != 0);

    uint32_t ehrlen;
    struct ring_item *rtmp;
    struct ring_item *tmp;
    
    ehrlen = EHR.n_virtualnodes * (EHR.nnodes + 1);
    rtmp = (struct ring_item *)cc_alloc(ehrlen * sizeof(struct ring_item));


    if(EHR.nnodes != 0) {
        for(int i = 0; i < EHR.n_virtualnodes * EHR.nnodes; i ++) {
            rtmp[i].hvalue = EHR.ritem[i].hvalue;
            rtmp[i].parent_id = EHR.ritem[i].parent_id;
        }
    }

    for(int i = EHR.n_virtualnodes * EHR.nnodes; i < ehrlen; i ++) {
        tmp = (struct ring_item *)cc_alloc(sizeof(struct ring_item));
        uint32_t virtualid = (log_id << 2) | (i - EHR.n_virtualnodes * EHR.nnodes);  // move 2 bits to contact i, namely n_virtualnode < 4
        tmp->hvalue = ehr_xxhash(virtualid);
        tmp->parent_id = log_id;
        rtmp[i] = *tmp;
        tmp = NULL;
    }

    EHR.nnodes ++;

    tmp = EHR.ritem;
    EHR.ritem = rtmp;
    rtmp = NULL;
    free(tmp);

    qsort(EHR.ritem, ehrlen, sizeof(struct ring_item), compare);
}

void EHR_remove_node(uint32_t log_id)
{
    assert(EHR.nnodes != 0);

    uint32_t ehrlen;
    struct ring_item *rtmp;
    struct ring_item *tmp;
    int j  = 0;

    ehrlen = EHR.n_virtualnodes * (EHR.nnodes - 1);

    rtmp = (struct ring_item *)cc_alloc(ehrlen * sizeof(struct ring_item));

    for(int i = 0; i < EHR.n_virtualnodes * EHR.nnodes; i ++) {
        if(EHR.ritem[i].parent_id != log_id){
            assert(j < ehrlen);
            rtmp[j].hvalue = EHR.ritem[i].hvalue;
            rtmp[j].parent_id = EHR.ritem[i].parent_id;
            j ++;
        }
    }

    tmp = EHR.ritem;
    EHR.ritem = rtmp;
    rtmp = NULL;
    free(tmp);
}

static inline uint64_t
_ehr_bucket_key(uint64_t exp_time)
{
    return exp_time / (TIME_WINDOW * EHR_BUCKET_GROUP);
}

bool
EHR_try_grow_bucket(const uint64_t exp_time)
{
#if defined(MLOG_ABLATION_KEY_HASH) && MLOG_ABLATION_KEY_HASH
    (void)exp_time;
    return false;
#endif
    _ehr_env_maybe_init();
    if (ehr_disable_grow) {
        return false;
    }

    uint64_t bucket = _ehr_bucket_key(exp_time);
    uint8_t max_k = _ehr_bucket_max_k();

    pthread_rwlock_wrlock(&bucket_rwlock);
    struct ehr_bucket_entry *entry = _bucket_lookup(bucket, true);
    if (entry == NULL) {
        pthread_rwlock_unlock(&bucket_rwlock);
        return false;
    }

    if (entry->k >= max_k) {
        pthread_rwlock_unlock(&bucket_rwlock);
        return false;
    }

    entry->k++;

    if (entry->pressure_bias < EHR_BUCKET_BIAS_MAX) {
        uint8_t next = (uint8_t)(entry->pressure_bias + EHR_BUCKET_GROW_BIAS_STEP);
        entry->pressure_bias =
            (next < entry->pressure_bias || next > EHR_BUCKET_BIAS_MAX)
                ? EHR_BUCKET_BIAS_MAX
                : next;
    }
    _bucket_refresh_logs(entry);
    __atomic_add_fetch(&bucket_map_epoch, 1, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&bucket_rwlock);
    return true;
}

bool
EHR_try_rotate_bucket(const uint64_t exp_time)
{
#if defined(MLOG_ABLATION_KEY_HASH) && MLOG_ABLATION_KEY_HASH
    (void)exp_time;
    return false;
#endif
    _ehr_env_maybe_init();
    if (ehr_disable_rotate) {
        return false;
    }

    if (EHR.nnodes <= 1) {
        return false;
    }

    uint64_t bucket = _ehr_bucket_key(exp_time);
    pthread_rwlock_wrlock(&bucket_rwlock);
    struct ehr_bucket_entry *entry = _bucket_lookup(bucket, false);
    if (entry == NULL) {
        pthread_rwlock_unlock(&bucket_rwlock);
        return false;
    }

    entry->rotate_seed++;
    if (entry->pressure_bias < EHR_BUCKET_BIAS_MAX) {
        uint8_t next = (uint8_t)(entry->pressure_bias + EHR_BUCKET_ROTATE_BIAS_STEP);
        entry->pressure_bias =
            (next < entry->pressure_bias || next > EHR_BUCKET_BIAS_MAX)
                ? EHR_BUCKET_BIAS_MAX
                : next;
    }
    _bucket_refresh_logs(entry);
    __atomic_add_fetch(&bucket_map_epoch, 1, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&bucket_rwlock);
    return true;
}

uint32_t
EHR_get_node(const uint64_t exp_time, uint32_t key_hash)
{
#if defined(MLOG_ABLATION_KEY_HASH) && MLOG_ABLATION_KEY_HASH
    (void)exp_time;
    return EHR.nnodes == 0 ? 0 : key_hash % EHR.nnodes;
#else
    static __thread uint64_t tls_tiny_bucket = UINT64_MAX;
    static __thread uint8_t tls_tiny_k = 1;
    static __thread uint32_t tls_tiny_base = 0;
    static __thread uint64_t tls_tiny_epoch = 0;
    static __thread uint32_t tls_candidates[EHR_BUCKET_SPLIT_MAX];

    struct ehr_tls_route_cache_entry {
        uint64_t bucket;
        uint64_t epoch;
        uint8_t n_candidates;
        uint8_t valid;
        uint8_t _pad[2];
        uint32_t candidates[EHR_BUCKET_SPLIT_MAX];
    };
    static __thread struct ehr_tls_route_cache_entry
        tls_route_cache[EHR_TLS_ROUTE_CACHE_SLOTS];
    static __thread uint8_t tls_route_cache_ready = 0;

    uint64_t bucket = _ehr_bucket_key(exp_time);
    uint32_t nnodes = EHR.nnodes;
    uint8_t n_candidates = 0;
    uint64_t epoch = __atomic_load_n(&bucket_map_epoch, __ATOMIC_RELAXED);

    if (nnodes == 0) {
        return 0;
    }

    if (heap.heap_size <= (size_t)(1ULL << 30)) {
        uint8_t k = 1;
        uint8_t seed = 0;
        uint8_t max_k = _ehr_bucket_max_k();
        uint32_t base = 0;
        if (bucket == tls_tiny_bucket && epoch == tls_tiny_epoch) {
            k = tls_tiny_k;
            base = tls_tiny_base;
        } else {
            struct ehr_bucket_entry *entry = NULL;
            pthread_rwlock_rdlock(&bucket_rwlock);
            entry = _bucket_lookup(bucket, false);
            if (entry != NULL) {
                if (entry->k > 0) {
                    k = entry->k;
                }
                seed = entry->rotate_seed;
            }
            pthread_rwlock_unlock(&bucket_rwlock);

            if (entry != NULL) {
                if (k > max_k) {
                    k = max_k;
                }
                if (k == 0) {
                    k = 1;
                }
                uint64_t mix = bucket ^
                    ((uint64_t)seed * 0x9E3779B97F4A7C15ULL);
                base = ehr_xxhash(mix) % nnodes;
            } else {
                uint8_t default_n = _ehr_fill_default_candidates(
                    bucket, nnodes, tls_candidates);
                k = (default_n == 0) ? 1 : default_n;
                base = tls_candidates[0];
            }
            tls_tiny_bucket = bucket;
            tls_tiny_k = k;
            tls_tiny_base = base;
            tls_tiny_epoch = epoch;
        }
        uint32_t sub = (k > 1) ? (key_hash % k) : 0;
        return (base + sub) % nnodes;
    }

    if (tls_route_cache_ready == 0) {
        cc_memset(tls_route_cache, 0, sizeof(tls_route_cache));
        tls_route_cache_ready = 1;
    }

    uint32_t slot = (uint32_t)(bucket & (uint64_t)(EHR_TLS_ROUTE_CACHE_SLOTS - 1u));
    struct ehr_tls_route_cache_entry *route_ent = &tls_route_cache[slot];
    if (!(route_ent->valid &&
          route_ent->bucket == bucket &&
          route_ent->n_candidates > 0 &&
          route_ent->epoch == epoch)) {
        struct ehr_bucket_entry *entry = NULL;
        pthread_rwlock_rdlock(&bucket_rwlock);
        entry = _bucket_lookup(bucket, false);
        if (entry != NULL && entry->n_logs > 0) {
            n_candidates = entry->n_logs;
            if (n_candidates > EHR_BUCKET_SPLIT_MAX) {
                n_candidates = EHR_BUCKET_SPLIT_MAX;
            }
            for (uint8_t i = 0; i < n_candidates; i++) {
                tls_candidates[i] = entry->logs[i];
            }
        }
        pthread_rwlock_unlock(&bucket_rwlock);

        if (n_candidates == 0) {
            n_candidates = _ehr_fill_default_candidates(
                bucket, nnodes, tls_candidates);
        }

        if (n_candidates == 0) {
            tls_candidates[0] = ehr_xxhash(bucket) % nnodes;
            n_candidates = 1;
        }
        route_ent->bucket = bucket;
        route_ent->epoch = epoch;
        route_ent->n_candidates = n_candidates;
        route_ent->valid = 1;
        for (uint8_t i = 0; i < n_candidates; i++) {
            route_ent->candidates[i] = tls_candidates[i];
        }
    } else {
        n_candidates = route_ent->n_candidates;
        for (uint8_t i = 0; i < n_candidates; i++) {
            tls_candidates[i] = route_ent->candidates[i];
        }
    }

    if (n_candidates == 0) {
        return ehr_xxhash(bucket) % nnodes;
    }

    uint32_t sub = (n_candidates > 1) ? (key_hash % n_candidates) : 0;
    uint32_t chosen = tls_candidates[sub];
#if EHR_DEBUG_ROUTE
    static __thread uint32_t debug_emit = 0;
    if (debug_emit < 32u) {
        fprintf(stderr,
                "[ehr-route] bucket=%" PRIu64 " n=%u sub=%u key_hash=%u chosen=%u"
                " c0=%u c1=%u c2=%u c3=%u\n",
                bucket,
                (unsigned)n_candidates,
                (unsigned)sub,
                (unsigned)key_hash,
                (unsigned)chosen,
                (n_candidates > 0) ? tls_candidates[0] : UINT32_MAX,
                (n_candidates > 1) ? tls_candidates[1] : UINT32_MAX,
                (n_candidates > 2) ? tls_candidates[2] : UINT32_MAX,
                (n_candidates > 3) ? tls_candidates[3] : UINT32_MAX);
        debug_emit++;
    }
#endif
    return chosen;
#endif
}
