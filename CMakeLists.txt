cmake_minimum_required(VERSION 3.16)
project(distributed_kv_store CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(SANITIZE "Build with AddressSanitizer and UBSan" OFF)
add_compile_options(-Wall -Wextra -Wshadow)
if(SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)

add_library(kv STATIC
  src/resp.cpp src/dict.cpp src/store.cpp src/commands.cpp src/aof.cpp
  src/net.cpp src/server.cpp src/hash_ring.cpp src/router.cpp src/flags.cpp)
target_include_directories(kv PUBLIC src)
target_link_libraries(kv PUBLIC Threads::Threads)

add_executable(kvserver src/server_main.cpp)
target_link_libraries(kvserver kv)
add_executable(kvrouter src/router_main.cpp)
target_link_libraries(kvrouter kv)
add_executable(ring_stats src/ring_stats.cpp)
target_link_libraries(ring_stats kv)

enable_testing()
find_package(GTest)
if(NOT GTest_FOUND)
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz)
  FetchContent_MakeAvailable(googletest)
endif()

add_executable(unit_tests
  tests/unit/resp_test.cpp tests/unit/dict_test.cpp tests/unit/lru_test.cpp
  tests/unit/store_test.cpp tests/unit/commands_test.cpp tests/unit/aof_test.cpp
  tests/unit/backlog_test.cpp tests/unit/ring_test.cpp)
target_link_libraries(unit_tests kv GTest::gtest_main)
include(GoogleTest)
gtest_discover_tests(unit_tests)

# Starts real server processes. Needs python3; uses redis-server if installed.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  foreach(suite protocol persistence limits replication router)
    add_test(NAME integration_${suite}
      COMMAND ${Python3_EXECUTABLE} -B -W ignore::ResourceWarning
              ${CMAKE_SOURCE_DIR}/tests/integration/test_${suite}.py -v)
    set_tests_properties(integration_${suite} PROPERTIES
      ENVIRONMENT "KV_BIN=${CMAKE_BINARY_DIR}" TIMEOUT 300)
  endforeach()
endif()
