cmake_minimum_required(VERSION 3.22)
project(trace_convert C)

set(HASHMAP hashmap/hashUtil.c hashmap/hashUtil.h hashmap/hashing.h)
add_executable(wc workload_convert.c ${HASHMAP})
add_executable(wcMeta workload_convert2.c ${HASHMAP})
