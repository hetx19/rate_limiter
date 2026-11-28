add_executable(clock_test clock_test.cpp)
target_link_libraries(clock_test PRIVATE rl_core GTest::gtest_main)

add_executable(token_bucket_test token_bucket_test.cpp)
target_link_libraries(token_bucket_test PRIVATE rl_core GTest::gtest_main)

add_executable(gcra_test gcra_test.cpp)
target_link_libraries(gcra_test PRIVATE rl_core GTest::gtest_main)

add_executable(sliding_window_test sliding_window_test.cpp)
target_link_libraries(sliding_window_test PRIVATE rl_core GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(clock_test)
gtest_discover_tests(token_bucket_test)
gtest_discover_tests(gcra_test)
gtest_discover_tests(sliding_window_test)

