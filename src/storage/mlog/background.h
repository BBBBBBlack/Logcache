#ifndef __H_STORAGE_MLOG_BACKGROUND__
#define __H_STORAGE_MLOG_BACKGROUND__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void
background_setup(void);

void
background_teardown(void);

void
start_background_thread(void *arg);

void
mlog_schedule_gc(uint32_t log_id);

void
mlog_schedule_gc_front(uint32_t log_id);

void
mlog_report_gc_result(uint32_t log_id, uint32_t moved, uint32_t deleted);

void
mlog_gc_done(uint32_t log_id);

#ifdef __cplusplus
}
#endif

#endif /* __H_STORAGE_MLOG_BACKGROUND__ */
