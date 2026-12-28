#ifndef __H_STORAGE_MLOG_LEARNEDINDEX__
#define __H_STORAGE_MLOG_LEARNEDINDEX__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdint.h>

#ifndef CC_TIME_TYPES_DEFINED
typedef int32_t proc_time_i;
#endif

#ifdef __cplusplus
extern "C" {
#endif

void
learnedindex_setup(void);

void
learnedindex_teardown(void);

/*
 * Periodic background entry: collect expired statistics, sort logs by
 * urgency (capacity + item count), and perform GC in that order.
 */
bool
learnedindex_run(proc_time_i now);

/* Apply queued index updates without waiting for the next GC scan. */
void
learnedindex_drain(void);

bool
learnedindex_log_has_expired(uint32_t log_id, proc_time_i now);

/*
 * Delete expired items in a given log. Returns reclaimed bytes.
 */
size_t
learnedindex_delete_expired(uint32_t log_id, proc_time_i now);

bool
learnedindex_record_insert(uint32_t log_id, uint32_t offset, uint32_t exp_time);

void
learnedindex_record_delete(uint32_t log_id, uint32_t offset, uint32_t exp_time,
                           bool tracked);

void
learnedindex_record_move(uint32_t log_id, uint32_t old_offset, uint32_t new_offset,
        uint32_t exp_time, bool tracked);

#ifdef __cplusplus
}
#endif

#endif // __H_STORAGE_MLOG_LEARNEDINDEX__
