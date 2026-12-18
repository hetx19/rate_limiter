add_executable(clock_test clock_test.cpp)
target_link_libraries(clock_test PRIVATE rl_core GTest::gtest_main)

add_executable(token_bucket_test token_bucket_test.cpp)
target_link_libraries(token_bucket_test PRIVATE rl_core GTest::gtest_main)

add_executable(gcra_test gcra_test.cpp)
target_link_libraries(gcra_test PRIVATE rl_core GTest::gtest_main)

add_executable(sliding_window_test sliding_window_test.cpp)
target_link_libraries(sliding_window_test PRIVATE rl_core GTest::gtest_main)

add_executable(store_test store_test.cpp)
target_link_libraries(store_test PRIVATE rl_store GTest::gtest_main)
target_include_directories(store_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

add_executable(limit_config_test limit_config_test.cpp)
target_link_libraries(limit_config_test PRIVATE rl_limit_config GTest::gtest_main)
target_include_directories(limit_config_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

include(GoogleTest)
gtest_discover_tests(clock_test)
gtest_discover_tests(token_bucket_test)
gtest_discover_tests(gcra_test)
gtest_discover_tests(sliding_window_test)
gtest_discover_tests(store_test)
gtest_discover_tests(limit_config_test)

add_subdirectory(integration)

