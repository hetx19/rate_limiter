cmake_minimum_required(VERSION 3.22)
project(ratelimiter LANGUAGES CXX)

# Target standard C++20 without compiler-specific extensions
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Strict warnings
add_compile_options(-Wall -Wextra -Wpedantic)

# Optional sanitizer flags (e.g. -DRL_SANITIZER=thread or -DRL_SANITIZER=address,undefined)
set(RL_SANITIZER "" CACHE STRING
    "Sanitizer list (e.g. thread, or address,undefined)")

if(RL_SANITIZER)
    add_compile_options(-fsanitize=${RL_SANITIZER} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${RL_SANITIZER})
endif()

# GoogleTest (pinned release tag)
include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# Header-only core library
add_library(rl_core INTERFACE)
target_include_directories(rl_core INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

enable_testing()
add_subdirectory(tests)
add_subdirectory(bench)

