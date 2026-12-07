enable_language(CXX)

set(MLOG_ABLATION "full" CACHE STRING "LogCache ablation: full, key_hash, simple_expiry, chain_hash")
set_property(CACHE MLOG_ABLATION PROPERTY STRINGS full key_hash simple_expiry chain_hash)
option(MLOG_ABLATION_FORCE_EXPIRY_INDEX "Keep expiration index active for single-thread ablations" OFF)
if(NOT MLOG_ABLATION MATCHES "^(full|key_hash|simple_expiry|chain_hash)$")
    message(FATAL_ERROR "Unknown MLOG_ABLATION: ${MLOG_ABLATION}")
endif()

if(MLOG_ABLATION STREQUAL "chain_hash")
    set(MLOG_HASHTABLE_SOURCE ./hashtable_chain.c)
else()
    set(MLOG_HASHTABLE_SOURCE ./hashtable.c)
endif()

add_library(mlog
        ./background.c
        ${MLOG_HASHTABLE_SOURCE}
        ./item.c
        ./learnedindex.cpp
        ./mlog.c
        ./ehr.c
        )
target_link_libraries(mlog PUBLIC datapool rdtsc pthread stdc++ atomic)
if(MLOG_ABLATION_FORCE_EXPIRY_INDEX)
    target_compile_definitions(mlog PRIVATE MLOG_ABLATION_FORCE_EXPIRY_INDEX=1)
endif()
if(MLOG_ABLATION STREQUAL "key_hash")
    target_compile_definitions(mlog PRIVATE MLOG_ABLATION_KEY_HASH=1)
elseif(MLOG_ABLATION STREQUAL "simple_expiry")
    target_compile_definitions(mlog PRIVATE MLOG_ABLATION_SIMPLE_EXPIRY_INDEX=1)
endif()

# mlog is benchmark-sensitive; build this target with aggressive optimization
# regardless of global build type.
target_compile_options(mlog PRIVATE
        $<$<COMPILE_LANGUAGE:C>:-O3 -march=native
            --param=large-function-growth=2000
            --param=inline-unit-growth=300
            --param=max-inline-insns-single=1200
            -flto>
        $<$<COMPILE_LANGUAGE:CXX>:-O3 -march=native -mavx2 -flto>
        )
target_link_options(mlog PRIVATE -flto)
target_compile_definitions(mlog PRIVATE NDEBUG)
