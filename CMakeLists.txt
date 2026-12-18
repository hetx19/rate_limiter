cmake_minimum_required(VERSION 3.22)

project(ratelimiter LANGUAGES CXX C)

# C++23 enables std::expected<T,E> used by IRateLimitStore::acquire().
# Zero semantic change to existing code (C++23 is a strict superset of C++20).
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Strict warnings apply to our own targets. Third-party targets included via
# FetchContent are not subject to these (they set their own warning levels).
add_compile_options(-Wall -Wextra -Wpedantic)

# Optional sanitizer flags (e.g. -DRL_SANITIZER=thread or -DRL_SANITIZER=address,undefined)
set(RL_SANITIZER "" CACHE STRING
    "Sanitizer list (e.g. thread, or address,undefined)")

if(RL_SANITIZER)
    add_compile_options(-fsanitize=${RL_SANITIZER} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${RL_SANITIZER})
endif()

include(FetchContent)

# GoogleTest (pinned release tag, unchanged from previous phases)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Scope policy version 3.10 around vendored deps (hiredis 1.2.0, redis++ 1.3.13)
# that declare cmake_minimum_required(< 3.10), avoiding CMake 4.x errors and
# < 3.10 deprecation warnings without modifying third-party files.
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)

# hiredis v1.2.0: build static and disable find_package inside redis-plus-plus
# so CHECK_SYMBOL_EXISTS uses raw HIREDIS_HEADER/HIREDIS_LIB paths instead of
# FetchContent IMPORTED targets (which try_compile sub-projects cannot see).
FetchContent_Declare(
    hiredis
    GIT_REPOSITORY https://github.com/redis/hiredis.git
    GIT_TAG        v1.2.0
    OVERRIDE_FIND_PACKAGE
)
set(DISABLE_TESTS ON CACHE BOOL "Disable hiredis self-tests" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(hiredis)

# Capture hiredis source and build dirs before BUILD_SHARED_LIBS is restored.
FetchContent_GetProperties(hiredis
    SOURCE_DIR hiredis_source_dir
    BINARY_DIR hiredis_binary_dir)

# Restore BUILD_SHARED_LIBS so googletest and other targets are unaffected.
unset(BUILD_SHARED_LIBS CACHE)

# hiredis v1.2.0 puts headers at repo root, but redis++ includes <hiredis/hiredis.h>;
# expose a hiredis/ symlink in the build tree for HIREDIS_HEADER.
set(hiredis_staging_include "${CMAKE_BINARY_DIR}/_deps/hiredis-include")
file(MAKE_DIRECTORY "${hiredis_staging_include}")
if(POLICY CMP0205)
    cmake_policy(SET CMP0205 NEW)
endif()
file(CREATE_LINK "${hiredis_source_dir}" "${hiredis_staging_include}/hiredis"
    RESULT _link_result SYMBOLIC COPY_ON_ERROR)

# Suppress find_package(hiredis) inside redis-plus-plus so it uses the raw
# HIREDIS_HEADER / HIREDIS_LIB fallback branch instead of the FetchContent
# IMPORTED target, which is not visible inside try_compile sub-projects.
set(CMAKE_DISABLE_FIND_PACKAGE_hiredis ON CACHE BOOL "" FORCE)
# HIREDIS_HEADER: directory containing the hiredis/ include prefix.
set(HIREDIS_HEADER "${hiredis_staging_include}" CACHE PATH "" FORCE)
# HIREDIS_LIB: static library path; does not exist at configure time, so
# CHECK_SYMBOL_EXISTS will simply report the symbol absent (correct for 1.2.0).
set(HIREDIS_LIB "${hiredis_binary_dir}/libhiredis.a" CACHE FILEPATH "" FORCE)

# Static redis-plus-plus 1.3.13 for connection pooling, EVALSHA, and typed errors.
FetchContent_Declare(
    redis_plus_plus
    GIT_REPOSITORY https://github.com/sewenew/redis-plus-plus.git
    GIT_TAG        1.3.13
)
set(REDIS_PLUS_PLUS_BUILD_TEST   OFF CACHE BOOL "Disable redis++ self-tests"  FORCE)
set(REDIS_PLUS_PLUS_BUILD_ASYNC  OFF CACHE BOOL "Disable async redis++ client" FORCE)
set(REDIS_PLUS_PLUS_BUILD_STATIC ON  CACHE BOOL "Build static redis++ library" FORCE)
# Disable the shared library: it also tries to link the raw HIREDIS_LIB path,
# and we only need the static variant here.
set(REDIS_PLUS_PLUS_BUILD_SHARED OFF CACHE BOOL "Disable shared redis++ library" FORCE)
FetchContent_MakeAvailable(redis_plus_plus)
unset(CMAKE_POLICY_VERSION_MINIMUM)

# redis-plus-plus generates hiredis_features.h in its build directory (not
# source directory). Consumers of redis++_static must add the build dir to
# their include path so #include "sw/redis++/hiredis_features.h" resolves.
FetchContent_GetProperties(redis_plus_plus BINARY_DIR redis_plus_plus_binary_dir)

# Replace the raw HIREDIS_LIB fallback path with hiredis::hiredis so CMake
# tracks build dependencies and sanitizer flags cleanly.
get_target_property(_rpp_link_libs redis++_static INTERFACE_LINK_LIBRARIES)
if(_rpp_link_libs)
    # Remove the raw path entry regardless of debug/release suffix variation.
    list(FILTER _rpp_link_libs EXCLUDE REGEX "libhiredis")
    set_target_properties(redis++_static PROPERTIES
        INTERFACE_LINK_LIBRARIES "${_rpp_link_libs}")
endif()
# Wire in the actual CMake target so incremental builds and sanitizer runs work.
target_link_libraries(redis++_static PUBLIC hiredis::hiredis)
# Expose hiredis headers and the redis++ generated header dir to consumers.
target_include_directories(redis++_static SYSTEM PUBLIC
    $<BUILD_INTERFACE:${hiredis_staging_include}>
    $<BUILD_INTERFACE:${redis_plus_plus_binary_dir}/src>)

# System dependencies for the gRPC service and JSON config loader.
find_package(yyjson CONFIG REQUIRED)
find_package(Protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)

# Generate Envoy RLS v3 C++/gRPC sources into the build directory.
set(RL_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
set(RL_PROTO_GEN_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${RL_PROTO_GEN_DIR}")

set(RL_PROTO_FILES
    "${RL_PROTO_DIR}/envoy/extensions/common/ratelimit/v3/ratelimit.proto"
    "${RL_PROTO_DIR}/envoy/service/ratelimit/v3/rls.proto"
)
set(RL_PROTO_SRCS
    "${RL_PROTO_GEN_DIR}/envoy/extensions/common/ratelimit/v3/ratelimit.pb.cc"
    "${RL_PROTO_GEN_DIR}/envoy/service/ratelimit/v3/rls.pb.cc"
    "${RL_PROTO_GEN_DIR}/envoy/service/ratelimit/v3/rls.grpc.pb.cc"
)
set(RL_PROTO_HDRS
    "${RL_PROTO_GEN_DIR}/envoy/extensions/common/ratelimit/v3/ratelimit.pb.h"
    "${RL_PROTO_GEN_DIR}/envoy/service/ratelimit/v3/rls.pb.h"
    "${RL_PROTO_GEN_DIR}/envoy/service/ratelimit/v3/rls.grpc.pb.h"
)

add_custom_command(
    OUTPUT ${RL_PROTO_SRCS} ${RL_PROTO_HDRS}
    COMMAND $<TARGET_FILE:protobuf::protoc>
        --proto_path=${RL_PROTO_DIR}
        --cpp_out=${RL_PROTO_GEN_DIR}
        --grpc_out=${RL_PROTO_GEN_DIR}
        --plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>
        ${RL_PROTO_FILES}
    DEPENDS ${RL_PROTO_FILES}
    COMMENT "Generating C++ and gRPC code from Envoy RLS v3 protos"
    VERBATIM
)

add_library(rl_proto STATIC ${RL_PROTO_SRCS})
target_compile_options(rl_proto PRIVATE -w)
target_include_directories(rl_proto SYSTEM PUBLIC
    $<BUILD_INTERFACE:${RL_PROTO_GEN_DIR}>
)
target_link_libraries(rl_proto PUBLIC
    gRPC::grpc++
    protobuf::libprotobuf
)

# Header-only core library (no I/O dependencies).
add_library(rl_core INTERFACE)
target_include_directories(rl_core INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# Compiled storage library; keeps redis-plus-plus types private to src/.
add_library(rl_store STATIC src/redis_store.cpp)
target_include_directories(rl_store PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
# src/ is PRIVATE: redis_store.hpp and redis++ headers stay out of the public
# interface seen by callers such as rls_service.
target_include_directories(rl_store PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(rl_store PUBLIC
    rl_core
    redis++::redis++_static
)

# Static startup rule registry (depends only on rl_core + yyjson).
add_library(rl_limit_config STATIC src/limit_config.cpp)
target_include_directories(rl_limit_config PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_include_directories(rl_limit_config PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(rl_limit_config PUBLIC
    rl_core
    yyjson::yyjson
)

# Envoy RLS v3 gRPC service library.
add_library(rl_service STATIC src/rls_service.cpp)
target_include_directories(rl_service PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_include_directories(rl_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(rl_service PUBLIC
    rl_store
    rl_limit_config
    rl_proto
)

add_executable(ratelimiter src/main.cpp)
target_include_directories(ratelimiter PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(ratelimiter PRIVATE
    rl_service
)

enable_testing()
add_subdirectory(tests)
add_subdirectory(bench)
