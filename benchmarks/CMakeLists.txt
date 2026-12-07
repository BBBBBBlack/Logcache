add_subdirectory(storage_slab)
add_subdirectory(storage_seg)
add_subdirectory(storage_LHD)
add_subdirectory(storage_mlog)

option(TRACE_BOX_LATENCY "Collect sampled get/set and internal hash latency csv in trace_replay" OFF)
set(TRACE_BOX_LATENCY_SAMPLE_SHIFT 10 CACHE STRING
    "Sample one latency point every 2^N qualifying get/set operations")

set(MODULES_SLAB
        bench_storage_slab
        slab)

set(MODULES_SEG
        bench_storage_seg
        seg)

set(MODULES_MLOG
        bench_storage_mlog
        mlog)

set(MODULES_LHD
        bench_storage_LHD
        LHD)


set(LIBS
        time
        ccommon-static
        ${CMAKE_THREAD_LIBS_INIT})

if (TRACE_BOX_LATENCY)
    target_compile_definitions(slab PRIVATE TRACE_BOX_LATENCY=1)
    target_compile_definitions(seg PRIVATE TRACE_BOX_LATENCY=1)
    target_compile_definitions(mlog PRIVATE TRACE_BOX_LATENCY=1)
    target_compile_definitions(LHD PRIVATE TRACE_BOX_LATENCY=1)
endif()


set(SOURCE_TRACE_REPLAY trace_replay/trace_replay.c trace_replay/reader.c shared.c)
add_executable(trace_replay_slab ${SOURCE_TRACE_REPLAY})
target_link_libraries(trace_replay_slab ${MODULES_SLAB} ${LIBS})
if (TRACE_BOX_LATENCY)
    target_compile_definitions(trace_replay_slab PRIVATE
        TRACE_BOX_LATENCY=1
        TRACE_BOX_LATENCY_SAMPLE_SHIFT=${TRACE_BOX_LATENCY_SAMPLE_SHIFT})
endif()

add_executable(trace_replay_seg ${SOURCE_TRACE_REPLAY})
target_link_libraries(trace_replay_seg ${MODULES_SEG} ${LIBS})
if (TRACE_BOX_LATENCY)
    target_compile_definitions(trace_replay_seg PRIVATE
        TRACE_BOX_LATENCY=1
        TRACE_BOX_LATENCY_SAMPLE_SHIFT=${TRACE_BOX_LATENCY_SAMPLE_SHIFT})
endif()

add_executable(trace_replay_mlog ${SOURCE_TRACE_REPLAY})
target_link_libraries(trace_replay_mlog ${MODULES_MLOG} ${LIBS})
target_compile_definitions(trace_replay_mlog PRIVATE TRACE_REPLAY_MLOG)
if (TRACE_BOX_LATENCY)
    target_compile_definitions(trace_replay_mlog PRIVATE
        TRACE_BOX_LATENCY=1
        TRACE_BOX_LATENCY_SAMPLE_SHIFT=${TRACE_BOX_LATENCY_SAMPLE_SHIFT})
endif()
target_compile_options(trace_replay_mlog PRIVATE -O3 -march=native -flto)
target_link_options(trace_replay_mlog PRIVATE -flto)

add_executable(trace_replay_LHD ${SOURCE_TRACE_REPLAY})
target_link_libraries(trace_replay_LHD ${MODULES_LHD} ${LIBS})
if (TRACE_BOX_LATENCY)
    target_compile_definitions(trace_replay_LHD PRIVATE
        TRACE_BOX_LATENCY=1
        TRACE_BOX_LATENCY_SAMPLE_SHIFT=${TRACE_BOX_LATENCY_SAMPLE_SHIFT})
endif()
