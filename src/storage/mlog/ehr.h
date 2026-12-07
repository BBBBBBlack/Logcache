#pragma once

#include "constant.h"
#include "cc_bstring.h"
#include <hash/xxhash.h>
#include <time/time.h>

struct expiration_info {
    uint32_t log_id;
    uint64_t expired_time;
};

struct ring_item {
    uint32_t hvalue;
    uint32_t parent_id;
};

struct ring {
    struct ring_item *ritem;
    uint8_t n_virtualnodes;
    uint32_t nnodes;
};

uint32_t ehr_hash(const uint64_t key);
uint32_t ehr_hash2(const uint64_t key);
uint32_t ehr_xxhash(const uint64_t key);

void EHR_setup(void);
void EHR_add_node(uint32_t log_id);
void EHR_remove_node(uint32_t log_id);
uint32_t EHR_get_node(const uint64_t exp_time, uint32_t key_hash);
bool EHR_try_grow_bucket(const uint64_t exp_time);
bool EHR_try_rotate_bucket(const uint64_t exp_time);
