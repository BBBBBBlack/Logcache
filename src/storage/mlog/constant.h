#ifndef __H_MLOG_CONSTANT
#define __H_MLOG_CONSTANT

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>
#include <cc_util.h>

/* TTL related */
#define TTL_BITS        24u
#define TTL_BOUNDARY    (1u << TTL_BITS)
#define MAX_TTL         (TTL_BOUNDARY - 1)

/* mLog related */
#define MAX_MLOG_MEM (10ULL * GiB)
#define MLOG_MEM MAX_MLOG_MEM
#define MLOG_NUMBER 20

/* eviction options, should be defined in evict related headers */
#define MLOG_EVICT_OPT 0 
#define MLOG_USE_CAS true
#define MLOG_N_MAX_GC 1
#define N_THREAD 1
#define MLOG_DATAPOOL "MLOG_POOL"
#define MLOG_DATAPOOL_NAME "MLOG_DATAPOOL"

#define LOG_EXPANSION_RATE 2.5
#define LOG_SHRINKAGE_RATE 0.5

#define INITIAL_LOG_SIZE (4 * KiB)
#define ITEM_SIZE_MAX (INITIAL_LOG_SIZE - ITEM_HDR_SIZE)

#define LOG_EXPANSION_MIN_INTERVAL 1 /* seconds */
#define LOG_EXPANSION_MIN_DELTA KiB
#define LOG_SHRINKAGE_MIN_INTERVAL 60 /* seconds */
#define LOG_SHRINKAGE_MIN_CAP (1 * MiB)
#define LOG_SHRINKAGE_MIN_HEADROOM (32 * KiB)
#define LOG_GC_MIN_INTERVAL 2 /* seconds */
#define LOG_GC_ITEM_THRESHOLD 1
#define LOG_GC_EMERGENCY_MIN_INTERVAL 1 /* seconds */
#define LOG_GC_NO_BENEFIT_INTERVAL 30 /* seconds */
#define LOG_GC_NO_BENEFIT_DELETED_THRESHOLD 0
#define LOG_GC_BYPASS_REMAINING_MIN (64 * KiB)
#define LOG_GC_BYPASS_REMAINING_RATIO 10 /* 1/ratio of cap */
#define LOG_GC_WAIT_REF_TIMEOUT 2 /* seconds */
#define LOG_GC_ABORT_BACKOFF 30 /* proc-time seconds before retry after backup abort */
#define LOG_GC_SLICE_MAX_MS 100 /* max per GC slice */
#define LOG_GC_SLICE_MAX_ITEMS 8192 /* max moved/deleted items per slice */
/*
 * In single-front-thread replay, long GC slices keep one log unavailable and
 * amplify set-side reserve miss cascades. Use smaller per-slice budgets to
 * reduce GC-induced write stalls without changing GC correctness.
 */
#define LOG_GC_SLICE_MAX_MS_SINGLE_FRONT 60
#define LOG_GC_SLICE_MAX_ITEMS_SINGLE_FRONT 4096
#define LOG_GC_ROUND_MAX_LOGS 4
#define LOG_GC_ROUND_MAX_SECONDS 1
#define LOG_GC_PROFILE_INTERVAL 0 /* disabled by default */
#define LOG_LI_RUN_INTERVAL 60 /* seconds in proc-time domain */
#define LOG_GC_FRONT_GLOBAL_MIN_INTERVAL 1 /* seconds */
#define LOG_GC_FRONT_LOG_MIN_INTERVAL 2 /* seconds */
#define LOG_GC_FRONT_MAX_STREAK 8
#define LOG_GC_BUSY_REQUEUE_MIN_INTERVAL 1 /* seconds */
#define LOG_GC_BUSY_SPIN_US 200 /* short wait before requeue when only r_ref blocks GC */
#define LOG_GC_DIAG_INTERVAL 0 /* disabled by default */
#define LOG_GC_DIAG_ALLOC_FAIL_SAMPLE_MASK 0x3FFFu
#define LOG_ALLOC_MAX_LOG_TRIES 3
#define LOG_ALLOC_MAX_EHR_RETRIES 2
#define LOG_HT_PUT_LAT_SAMPLE_SHIFT 20 /* sample 1/1,048,576 puts */

/* Hash & EHR related*/
#define HASH_POWER 16
#define HASHRING_LENGTH 10000
#define TIME_WINDOW 10
#define VIRTUAL_NODE_NUM 10 // Number of virtual nodes per partition
#define EHR_BUCKET_GROUP 180
#define EHR_BUCKET_SPLIT_MAX 16
#define EHR_BUCKET_MAP_SIZE 65536

/* item related */
#define ITEM_HDR_SIZE           offsetof(struct item, end)
#define ITEM_CAS_SIZE           (use_cas * sizeof(uint32_t))


static size_t
align_to_8byte(size_t sz)
{
    return (((sz - 1) >> 3u) + 1u) << 3u;
}

#endif //__H_MLOG_CONSTANT
