add_executable(bucket_bench bucket_bench.cpp)
target_link_libraries(bucket_bench PRIVATE rl_core)
# Standalone benchmark binary; output is captured to bench/results/<date>-<commit>/micro.txt
