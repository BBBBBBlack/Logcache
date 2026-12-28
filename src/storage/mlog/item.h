#ifndef __H_STORAGE_MLOG_ITEM__
#define __H_STORAGE_MLOG_ITEM__

#include "constant.h"
#include <cc_pool.h>
#include <time/time.h>
#include <cc_bstring.h>
#include <cc_metric.h>

typedef enum item_rstatus {
    ITEM_OK,
    ITEM_EOVERSIZED,
    ITEM_ENOMEM,
    ITEM_ENAN, /* not a number */
    ITEM_EOTHER,
} item_rstatus_e;

struct item {
    uint32_t klen : 8;        /* key length */
    uint32_t vlen : 24;        /* value length */
    uint32_t expiration_time; /* expiration time from initial time */
    uint32_t log_id;          /* target log id for this item */
    uint8_t is_num : 1;      /* whether this is a number */
    uint8_t deleted : 1;     /* whether this item is deleted */
    uint8_t olen : 6;        /* option length */
    uint8_t reserved[3];      /* [0]: expiration-index entry queued */
    char end[1];              /* start of optional data, key, value */  
};

static inline bool
item_li_tracked(const struct item *it)
{
    return __atomic_load_n(&it->reserved[0], __ATOMIC_ACQUIRE) != 0;
}

static inline void
item_li_set_tracked(struct item *it, bool tracked)
{
    __atomic_store_n(&it->reserved[0], tracked ? 1 : 0, __ATOMIC_RELEASE);
}

static inline uint32_t
item_keylen(const struct item *const it)
{
    return it->klen;
}

static inline uint32_t
item_nkey(const struct item *const it)
{
    return it->klen;
}

static inline uint32_t
item_vallen(const struct item *const it)
{
    return it->vlen;
}

static inline uint32_t
item_nval(const struct item *const it)
{
    return it->vlen;
}

static inline uint32_t
item_optlen(const struct item *const it)
{
    return it->olen;
}

static inline char*
item_opt(struct item *const it)
{
    if (it->olen != 0) {
        return it->end;
    } else {
        return NULL;
    }
}

static inline char*
item_optional(struct item *const it)
{
    return item_opt(it);
}

static inline char*
item_key(struct item *const it)
{
    return it->end + it->olen;
}

static inline char*
item_val(struct item *const it)
{
    return it->end + it->olen + it->klen;
}

static inline uint32_t
item_expiration_time(const struct item *const it)
{
    return it->expiration_time;
}

static inline uint32_t
item_size(uint32_t klen, uint32_t vlen, uint32_t olen)
{

    size_t sz = ITEM_HDR_SIZE + olen + klen;

#ifdef SUPPORT_INCR
    sz += it->vlen >= sizeof(uint64_t) ? it->vlen : sizeof(uint64_t);
#else
    sz += vlen;
#endif
    return align_to_8byte(sz);
}

static inline size_t
item_size_roundup(const struct item *const it)
{
    if (it == NULL) {
        ASSERT(0);

        return 0;
    }

    size_t sz = item_size(it->klen, it->vlen, it->olen);
    return align_to_8byte(sz);
}

static inline size_t
item_ntotal(const struct item *const it)
{
    return item_size_roundup(it);
}

static inline bool
item_is_deleted(const struct item *const it)
{
    return it->deleted != 0;
}

static inline bool
item_is_number(const struct item *const it)
{
    return it->is_num != 0;
}

static inline bool
item_is_expired(const struct item *const it, uint64_t now)
{
    if (it->expiration_time == 0) {
        return false;
    }
    return now >= it->expiration_time;
}

item_rstatus_e
item_incr(uint64_t *vint, struct item *it, uint64_t delta);

item_rstatus_e
item_decr(uint64_t *vint, struct item *it, uint64_t delta);

/*
 * decrement the ref counter
 */
void
item_release(struct item *it);


/* acquire an item */
struct item *
item_get(const struct bstring *key, uint64_t *cas);

/* existence check for replay get path; does not return an item reference */
bool
item_get_status(const struct bstring *key);

void
item_replay_skip_value_copy(bool skip);

/* this function does insert or update */
void
item_insert(struct item *it);

item_rstatus_e
item_reserve_with_ttl(struct item **it_p, const struct bstring *key,
                      const struct bstring *val, uint32_t vlen, uint8_t olen,
                      delta_time_i ttl);

void
item_backfill(struct item *it, const struct bstring *val);

/* replace the item in the hashtable with given item */
void
item_update(struct item *it);

void
item_update_expiration(struct item *it, const uint32_t ttl);

void
item_debug_get_insert_counters(uint64_t *insert_ok, uint64_t *insert_fail);

void
item_debug_get_alloc_fail_count(uint64_t *alloc_fail);

void
item_debug_get_ttl_reclaim_counters(uint64_t *reclaim_calls,
                                    uint64_t *force_calls,
                                    uint64_t *reclaimed_bytes);

void
item_debug_emit_bottleneck_summary(void);

/*
 * mark delete an item by key
 */
static inline void
item_mark_delete(struct item *it)
{
    it->deleted = 1;
}

/* Remove item from cache */
bool
item_delete(const struct bstring *key);

/* flush the cache */
void
item_flush(void);

#endif // __H_STORAGE_MLOG_ITEM__ +
