cmake_minimum_required(VERSION 3.16)
project(kvlite LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Pick one: cmake -S . -B build-tsan -DKVLITE_SANITIZE=thread
set(KVLITE_SANITIZE "" CACHE STRING "Sanitizer: address, thread, or empty")
if(KVLITE_SANITIZE STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
elseif(KVLITE_SANITIZE STREQUAL "thread")
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
elseif(KVLITE_SANITIZE)
  message(FATAL_ERROR "KVLITE_SANITIZE must be address or thread")
endif()

find_package(Threads REQUIRED)

# Everything except main() lives in a library so the tests and benchmark share it.
add_library(kvlite_core src/wal.cpp src/store.cpp src/protocol.cpp src/server.cpp)
target_include_directories(kvlite_core PUBLIC src)
target_compile_options(kvlite_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(kvlite_core PUBLIC Threads::Threads)

add_executable(kvlite src/main.cpp)
target_link_libraries(kvlite PRIVATE kvlite_core)

add_executable(kvlite_bench bench/bench.cpp)
target_link_libraries(kvlite_bench PRIVATE kvlite_core)

include(CTest)
if(BUILD_TESTING)
  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)  # silences a warning about download timestamps
  endif()
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)

  add_executable(kvlite_tests
    tests/lru_test.cpp tests/wal_test.cpp tests/store_test.cpp
    tests/protocol_test.cpp tests/server_test.cpp)
  target_link_libraries(kvlite_tests PRIVATE kvlite_core GTest::gtest_main)
  include(GoogleTest)
  gtest_discover_tests(kvlite_tests)
endif()
