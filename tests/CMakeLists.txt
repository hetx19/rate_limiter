add_executable(clock_test clock_test.cpp)
target_link_libraries(clock_test PRIVATE rl_core GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(clock_test)

