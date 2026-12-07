add_library(bench_storage_mlog storage_mlog.c)

target_link_libraries(bench_storage_mlog)
target_compile_options(bench_storage_mlog PRIVATE -O3 -march=native -flto)
target_link_options(bench_storage_mlog PRIVATE -flto)
