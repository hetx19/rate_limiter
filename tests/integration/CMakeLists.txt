add_executable(redis_store_test redis_store_test.cpp)
target_link_libraries(redis_store_test PRIVATE
    rl_store
    GTest::gtest_main
)

# Allow the test to include redis_store.hpp (for RedisStoreConfig and
# the public classify_exception method) and hiredis.h (for HiredisAdmin).
target_include_directories(redis_store_test PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

# RL_LUA_DIR is baked in at configure time so the test does not depend on the
# working directory when run via ctest.
target_compile_definitions(redis_store_test PRIVATE
    RL_LUA_DIR="${CMAKE_SOURCE_DIR}/scripts/lua"
)

include(GoogleTest)
gtest_discover_tests(redis_store_test PROPERTIES LABELS integration)

add_executable(rls_test rls_test.cpp)
target_link_libraries(rls_test PRIVATE
    rl_service
    GTest::gtest_main
)
target_include_directories(rls_test PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)
gtest_discover_tests(rls_test DISCOVERY_TIMEOUT 30 PROPERTIES LABELS rls)
