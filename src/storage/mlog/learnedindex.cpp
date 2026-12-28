#include "learnedindex.h"
#include "background.h"
#include "hashtable.h"
#include "item.h"
#include "mlog.h"

#include <cc_debug.h>
#include <cc_option.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <inttypes.h>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#ifndef MLOG_ABLATION_FORCE_EXPIRY_INDEX
#define MLOG_ABLATION_FORCE_EXPIRY_INDEX 0
#endif

#ifndef _GETOPT_H
#define _GETOPT_H 1
#endif

#if !defined(MLOG_ABLATION_SIMPLE_EXPIRY_INDEX) || !MLOG_ABLATION_SIMPLE_EXPIRY_INDEX
#include "FINEdex/learnedindex/masstree.h"
#include "FINEdex/learnedindex/masstree_impl.h"
#endif

extern mlog_heapinfo_st heap;
extern mlog_options_st *mlog_options;

namespace {

struct li_key {
    uint32_t exp;
    uint32_t log_id;
    uint32_t offset;
    uint32_t pad;
};

static inline bool
operator<(const li_key &a, const li_key &b)
{
    if (a.exp != b.exp) return a.exp < b.exp;
    if (a.log_id != b.log_id) return a.log_id < b.log_id;
    return a.offset < b.offset;
}

static inline bool
operator>(const li_key &a, const li_key &b)
{
    return b < a;
}

static inline bool
operator<=(const li_key &a, const li_key &b)
{
    return !(b < a);
}

static inline bool
operator>=(const li_key &a, const li_key &b)
{
    return !(a < b);
}

static inline bool
operator==(const li_key &a, const li_key &b)
{
    return a.exp == b.exp && a.log_id == b.log_id && a.offset == b.offset;
}

#if defined(MLOG_ABLATION_SIMPLE_EXPIRY_INDEX) && MLOG_ABLATION_SIMPLE_EXPIRY_INDEX
struct index_t {
    std::map<li_key, uint64_t> entries;

    void insert(const li_key &key, uint64_t value) { entries[key] = value; }
    bool remove(const li_key &key) { return entries.erase(key) != 0; }
    void range_scan(const li_key &begin, const li_key &end,
                    std::vector<std::pair<li_key, uint64_t>> &out) const
    {
        for (auto it = entries.lower_bound(begin);
             it != entries.end() && !(end < it->first); ++it) {
            out.emplace_back(*it);
        }
    }
};
#else
using index_t = FINEdex::Masstree<li_key, uint64_t>;
#endif

static index_t *g_index = nullptr;
static std::shared_mutex g_index_mtx;
static uint32_t g_nlog = 0;
static bool g_ready = false;
static bool g_disabled_fast = false;
static std::vector<uint32_t> g_expired_cnt;
static std::vector<proc_time_i> g_last_queued_at;
static proc_time_i g_last_scan_at = 0;
static constexpr uint32_t kTrackHorizonSec = 48U * 3600U;
static constexpr size_t kPendingLimit = 16384;

enum class li_event_kind : uint8_t { insert, remove, move };

struct li_event {
    li_key old_key;
    li_key new_key;
    li_event_kind kind;
};

static std::mutex g_queue_mtx;
static std::mutex g_apply_mtx;
static std::vector<li_event> g_pending;
static std::vector<li_event> g_processing;


static inline li_key
make_key(uint32_t exp, uint32_t log_id, uint32_t offset)
{
    li_key k{exp, log_id, offset, 0};
    return k;
}

static inline uint64_t
pack_val(uint32_t log_id, uint32_t offset)
{
    return ((uint64_t)log_id << 32) | (uint64_t)offset;
}

static inline void
unpack_val(uint64_t val, uint32_t *log_id, uint32_t *offset)
{
    *log_id = (uint32_t)(val >> 32);
    *offset = (uint32_t)(val & 0xffffffffu);
}

static inline size_t
item_alloc_size(const struct item *it)
{
    return item_size(it->klen, it->vlen, it->olen);
}

static inline bool
should_track_expiration(uint32_t exp_time)
{
    if (exp_time == 0) {
        return false;
    }

    proc_time_i now = time_proc_sec();
    uint64_t horizon_end = (uint64_t)(now > 0 ? now : heap.time_started) +
                           kTrackHorizonSec;
    return (uint64_t)exp_time <= horizon_end;
}

static void
drain_pending(void)
{
    std::lock_guard<std::mutex> apply_guard(g_apply_mtx);
    {
        std::lock_guard<std::mutex> queue_guard(g_queue_mtx);
        if (g_pending.empty()) {
            return;
        }
        g_pending.swap(g_processing);
    }

    std::unique_lock<std::shared_mutex> index_guard(g_index_mtx);
    for (const li_event &event : g_processing) {
        switch (event.kind) {
        case li_event_kind::insert:
            g_index->insert(event.new_key,
                            pack_val(event.new_key.log_id, event.new_key.offset));
            if (event.new_key.exp <= (uint32_t)g_last_scan_at) {
                g_expired_cnt[event.new_key.log_id]++;
            }
            break;
        case li_event_kind::remove:
            if (g_index->remove(event.old_key) &&
                event.old_key.exp <= (uint32_t)g_last_scan_at &&
                g_expired_cnt[event.old_key.log_id] > 0) {
                g_expired_cnt[event.old_key.log_id]--;
            }
            break;
        case li_event_kind::move:
            if (!g_index->remove(event.old_key) &&
                event.new_key.exp <= (uint32_t)g_last_scan_at) {
                g_expired_cnt[event.new_key.log_id]++;
            }
            g_index->insert(event.new_key,
                            pack_val(event.new_key.log_id, event.new_key.offset));
            break;
        }
    }
    g_processing.clear();
}

static void
enqueue_event(const li_event &event)
{
    for (;;) {
        {
            std::lock_guard<std::mutex> guard(g_queue_mtx);
            if (g_pending.size() < kPendingLimit) {
                g_pending.push_back(event);
                return;
            }
        }
        // Backpressure preserves delete/move events instead of leaving stale keys.
        drain_pending();
    }
}

} // namespace

extern "C" {

void
learnedindex_setup(void)
{
    if (g_disabled_fast || g_ready) {
        return;
    }
    /*
     * In single-thread lock-free replay mode, per-op LI maintenance costs
     * dominate foreground set latency; disable LI and rely on allocator/GC
     * direct signals instead.
     */
    if (!MLOG_ABLATION_FORCE_EXPIRY_INDEX && mlog_options != nullptr &&
        option_uint(&mlog_options->n_thread) <= 1 &&
        hashtable_lock_free_mode()) {
        g_disabled_fast = true;
        g_nlog = 0;
        g_expired_cnt.clear();
        g_last_queued_at.clear();
        g_last_scan_at = 0;
        log_info("learnedindex disabled in single-thread lock-free mode");
        return;
    }

    if (g_ready) {
        return;
    }

    g_nlog = heap.n_log;
    g_index = new index_t();
    g_pending.reserve(kPendingLimit);
    g_processing.reserve(kPendingLimit);
    g_expired_cnt.assign(g_nlog, 0);
    g_last_queued_at.assign(g_nlog, 0);
    g_last_scan_at = 0;
    g_ready = true;
}

void
learnedindex_teardown(void)
{
    g_disabled_fast = false;
    if (!g_ready) {
        return;
    }

    drain_pending();
    delete g_index;
    g_index = nullptr;
    g_nlog = 0;
    g_expired_cnt.clear();
    g_last_queued_at.clear();
    g_last_scan_at = 0;
    g_pending.clear();
    g_processing.clear();
    g_ready = false;
}

bool
learnedindex_record_insert(uint32_t log_id, uint32_t offset, uint32_t exp_time)
{
    if (g_disabled_fast) {
        return false;
    }
    if (!g_ready || log_id >= g_nlog) {
        return false;
    }

    if (!should_track_expiration(exp_time)) {
        return false;
    }

    li_key key = make_key(exp_time, log_id, offset);
    enqueue_event({key, key, li_event_kind::insert});
    return true;
}

void
learnedindex_record_delete(uint32_t log_id, uint32_t offset, uint32_t exp_time,
                           bool tracked)
{
    if (!tracked || g_disabled_fast) {
        return;
    }
    if (!g_ready || log_id >= g_nlog) {
        return;
    }

    if (!should_track_expiration(exp_time)) {
        return;
    }

    li_key key = make_key(exp_time, log_id, offset);
    enqueue_event({key, key, li_event_kind::remove});
}

void
learnedindex_record_move(uint32_t log_id, uint32_t old_offset, uint32_t new_offset,
        uint32_t exp_time, bool tracked)
{
    if (!tracked || g_disabled_fast) {
        return;
    }
    if (!g_ready || log_id >= g_nlog) {
        return;
    }

    if (!should_track_expiration(exp_time)) {
        return;
    }

    li_key old_key = make_key(exp_time, log_id, old_offset);
    li_key new_key = make_key(exp_time, log_id, new_offset);
    enqueue_event({old_key, new_key, li_event_kind::move});
}

void
learnedindex_drain(void)
{
    if (!g_disabled_fast && g_ready) {
        drain_pending();
    }
}

size_t
learnedindex_delete_expired(uint32_t log_id, proc_time_i now)
{
    if (g_disabled_fast) {
        return 0;
    }
    if (!g_ready || log_id >= g_nlog) {
        return 0;
    }

    struct mlog *log = &heap.mlogs[log_id];
    if (log->write_offset == 0) {
        return 0;
    }

    li_key begin = make_key(0, 0, 0);
    li_key end = make_key((uint32_t)now, UINT32_MAX, UINT32_MAX);

    std::vector<std::pair<li_key, uint64_t>> result;
    {
        std::shared_lock<std::shared_mutex> guard(g_index_mtx);
        g_index->range_scan(begin, end, result);
    }

    if (result.empty()) {
        return 0;
    }

    size_t reclaimed = 0;

    mlog_heap_wrlock();
    pthread_rwlock_wrlock(&log->rwlock);

    for (const auto &kv : result) {
        uint32_t r_log;
        uint32_t r_off;
        unpack_val(kv.second, &r_log, &r_off);
        if (r_log != log_id) {
            continue;
        }

        if (r_off >= log->write_offset) {
            learnedindex_record_delete(log_id, r_off, kv.first.exp, true);
            continue;
        }

        struct item *it = (struct item *)(log->base + r_off);
        size_t it_sz = item_alloc_size(it);
        if (it_sz == 0 || r_off + it_sz > log->write_offset) {
            learnedindex_record_delete(log_id, r_off, kv.first.exp, true);
            continue;
        }

        if (it->deleted ||
            it->expiration_time == 0 ||
            it->expiration_time > now) {
            learnedindex_record_delete(log_id, r_off, kv.first.exp, true);
            continue;
        }

        struct bstring key;
        key.data = item_key(it);
        key.len = it->klen;

        bool can_drop_live = hashtable_evict(key.data, key.len, log_id, r_off);
        if (!can_drop_live) {
            /*
             * Keep accounting safe: only drop live counters when this offset is
             * no longer the current hash mapping for the key.
             */
            uint32_t cur_log = UINT32_MAX;
            struct item *cur = hashtable_get(key.data, key.len, &cur_log, nullptr);
            if (cur == nullptr) {
                can_drop_live = true;
            } else if (cur_log != log_id) {
                can_drop_live = true;
            } else {
                uint32_t cur_off = (uint32_t)((uint8_t *)cur - log->base);
                if (cur_off != r_off) {
                    can_drop_live = true;
                }
            }
        }

        if (can_drop_live && !it->deleted) {
            it->deleted = 1;
            mlog_log_account_delete(log, (uint32_t)it_sz);
            reclaimed += it_sz;
        }

        learnedindex_record_delete(log_id, r_off, kv.first.exp, true);
    }

    pthread_rwlock_unlock(&log->rwlock);
    mlog_heap_wrunlock();

    return reclaimed;
}

bool
learnedindex_run(proc_time_i now)
{
    if (g_disabled_fast) {
        return false;
    }
    if (!g_ready || g_nlog == 0) {
        return false;
    }
    if (mlog_effective_no_gc_fast()) {
        return false;
    }


    drain_pending();

    struct log_stat {
        uint32_t log_id;
        uint32_t expired_items;
        uint32_t deleted_items;
        uint32_t live_items;
        uint32_t live_bytes;
        uint32_t write_offset;
        uint32_t dead_bytes;
        uint32_t remaining;
        size_t capacity;
    };

    std::vector<log_stat> stats;
    stats.reserve(g_nlog);

    std::vector<uint32_t> expired_cnt;
    {
        std::unique_lock<std::shared_mutex> guard(g_index_mtx);
        if (now > g_last_scan_at) {
            li_key begin = make_key((uint32_t)g_last_scan_at + 1, 0, 0);
            li_key end = make_key((uint32_t)now, UINT32_MAX, UINT32_MAX);
            std::vector<std::pair<li_key, uint64_t>> result;
            g_index->range_scan(begin, end, result);
            for (const auto &kv : result) {
                uint32_t r_log;
                uint32_t r_off;
                unpack_val(kv.second, &r_log, &r_off);
                if (r_log < g_nlog) {
                    g_expired_cnt[r_log]++;
                }
            }
            g_last_scan_at = now;
        }
        expired_cnt = g_expired_cnt;
    }

    for (uint32_t i = 0; i < g_nlog; i++) {
        struct mlog *log = &heap.mlogs[i];
        uint32_t total_items =
            __atomic_load_n(&log->n_total_items, __ATOMIC_RELAXED);
        uint32_t live_items =
            __atomic_load_n(&log->n_live_items, __ATOMIC_RELAXED);
        uint32_t live_bytes =
            __atomic_load_n(&log->live_bytes, __ATOMIC_RELAXED);
        uint32_t write_offset =
            __atomic_load_n(&log->write_offset, __ATOMIC_RELAXED);
        uint32_t deleted_items =
            (total_items > live_items) ? (total_items - live_items) : 0;
        uint32_t dead_bytes =
            (write_offset > live_bytes) ? (write_offset - live_bytes) : 0;
        uint32_t remaining = 0;
        size_t cap = mlog_log_capacity(i);
        if (cap > (size_t)write_offset) {
            size_t rem = cap - (size_t)write_offset;
            remaining = (rem > UINT32_MAX) ? UINT32_MAX : (uint32_t)rem;
        }
        stats.push_back({
            i,
            expired_cnt[i],
            deleted_items,
            live_items,
            live_bytes,
            write_offset,
            dead_bytes,
            remaining,
            cap,
        });
    }

    std::sort(stats.begin(), stats.end(),
        [](const log_stat &a, const log_stat &b) {
            bool a_low_space = (a.capacity > 0) &&
                ((size_t)a.remaining <= (a.capacity / 8));
            bool b_low_space = (b.capacity > 0) &&
                ((size_t)b.remaining <= (b.capacity / 8));
            if (a_low_space != b_low_space) {
                return a_low_space;
            }
            if (a.dead_bytes != b.dead_bytes) {
                return a.dead_bytes > b.dead_bytes;
            }
            uint32_t a_score = a.expired_items + a.deleted_items;
            uint32_t b_score = b.expired_items + b.deleted_items;
            uint64_t a_live = a.live_bytes > 0 ? a.live_bytes : 1;
            uint64_t b_live = b.live_bytes > 0 ? b.live_bytes : 1;
            uint64_t lhs = (uint64_t)a_score * b_live;
            uint64_t rhs = (uint64_t)b_score * a_live;
            if (lhs != rhs) {
                return lhs > rhs;
            }
            if (a_score != b_score) {
                return a_score > b_score;
            }
            if (a.capacity != b.capacity)
                return a.capacity > b.capacity;
            return a.live_items > b.live_items;
        });

    bool did_gc = false;
    std::string queued_logs;
    uint32_t queued_cnt = 0;
    const uint32_t max_list = 64;
    uint32_t threshold = LOG_GC_ITEM_THRESHOLD;
    uint32_t max_queue = 0;
    if (mlog_options != NULL) {
        threshold = (uint32_t)option_uint(&mlog_options->mlog_gc_item_threshold);
        max_queue = (uint32_t)option_uint(&mlog_options->mlog_n_max_gc);
        if (option_uint(&mlog_options->n_thread) <= 1 && max_queue > 1) {
            max_queue = 1;
        }
    }
    if (max_queue == 0 || max_queue > g_nlog) {
        max_queue = g_nlog;
    }

    for (const auto &st : stats) {
        if (queued_cnt >= max_queue) {
            break;
        }
        if (st.write_offset == 0 || st.capacity == 0) {
            continue;
        }
        uint32_t score = st.expired_items + st.deleted_items;
        bool low_space = (size_t)st.remaining <= (st.capacity / 8);
        uint32_t min_dead_bytes = (uint32_t)(st.capacity / 64);
        if (min_dead_bytes < (64 * KiB)) {
            min_dead_bytes = (64 * KiB);
        }
        if (low_space) {
            min_dead_bytes = (uint32_t)(st.capacity / 32);
            if (min_dead_bytes < (32 * KiB)) {
                min_dead_bytes = (32 * KiB);
            }
        }
        uint64_t avg_item_bytes = st.live_bytes /
                                  (st.live_items > 0 ? st.live_items : 1);
        uint64_t reclaim_est = (uint64_t)st.dead_bytes +
                               (uint64_t)st.expired_items * avg_item_bytes;
        if (reclaim_est < min_dead_bytes) {
            continue;
        }

        /*
         * Avoid enqueuing GC on tiny stale counts during steady state.
         * Under low-space pressure we still allow aggressive scheduling.
         */
        uint32_t min_score = threshold;
        if (!low_space) {
            uint32_t dyn = st.live_items >> 5; /* ~3.1% of live items */
            if (dyn < 128) {
                dyn = 128;
            }
            uint32_t dead_scaled = st.dead_bytes >> 12; /* roughly per 4KiB */
            if (dead_scaled > dyn) {
                dyn = dead_scaled;
            }
            if (dyn > min_score) {
                min_score = dyn;
            }
        }
        if (score < min_score) {
            continue;
        }

        struct mlog *log = &heap.mlogs[st.log_id];
        if (log->accessible == 0) {
            continue;
        }
        if (__atomic_load_n(&log->gc_in_progress, __ATOMIC_RELAXED) != 0) {
            continue;
        }
        if (!mlog_gc_backup_can_fit(st.log_id)) {
            continue;
        }
        proc_time_i last_gc =
            __atomic_load_n(&log->garbage_collection_at, __ATOMIC_RELAXED);
        proc_time_i li_min_interval = (proc_time_i)LOG_GC_MIN_INTERVAL;
        if (low_space) {
            if (li_min_interval < 4) {
                li_min_interval = 4;
            }
        } else {
            if (li_min_interval < 10) {
                li_min_interval = 10;
            }
        }
        if (last_gc != 0 &&
            (now - last_gc) < li_min_interval) {
            continue;
        }
        proc_time_i last_queued = g_last_queued_at[st.log_id];
        if (last_queued != 0 && (now - last_queued) < 300) {
            continue;
        }
        mlog_schedule_gc(st.log_id);
        g_last_queued_at[st.log_id] = now;
        if (queued_cnt < max_list) {
            if (!queued_logs.empty()) {
                queued_logs.append(",");
            }
            queued_logs.append(std::to_string(st.log_id));
        }
        queued_cnt++;
        did_gc = true;
    }

    if (queued_cnt > 0) {
        if (queued_cnt > max_list) {
            queued_logs.append(",...");
        }
        log_info("learnedindex_run now=%" PRIi32 " queued=%" PRIu32 " logs=%s",
                 now, queued_cnt, queued_logs.c_str());
    }

    return did_gc;
}

bool
learnedindex_log_has_expired(uint32_t log_id, proc_time_i now)
{
    (void)now;
    if (g_disabled_fast) {
        return false;
    }
    if (!g_ready || log_id >= g_nlog) {
        return false;
    }
    std::shared_lock<std::shared_mutex> guard(g_index_mtx);
    if (g_expired_cnt.size() != g_nlog) {
        return false;
    }
    return g_expired_cnt[log_id] > 0;
}

} // extern "C"
