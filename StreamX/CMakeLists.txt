cmake_minimum_required(VERSION 3.16)
project(streamx CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra)

# Sanitizers: -DSANITIZE=thread   or   -DSANITIZE=address   (never both in one build)
set(SANITIZE "" CACHE STRING "thread | address")
if(SANITIZE STREQUAL "thread")
  add_compile_options(-fsanitize=thread -g -O1)
  add_link_options(-fsanitize=thread)
elseif(SANITIZE STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -g -O1)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)

include_directories(common abr server third_party)

add_library(streamx_core STATIC server/http.cpp server/db.cpp server/server.cpp server/videos.cpp)
target_link_libraries(streamx_core PUBLIC Threads::Threads SQLite::SQLite3)

add_executable(streamx server/main.cpp)
target_link_libraries(streamx PRIVATE streamx_core)

add_executable(loadgen tools/loadgen/loadgen.cpp)
target_link_libraries(loadgen PRIVATE Threads::Threads)

# ---- tests (own tiny framework in tests/minitest.hpp, no downloads needed) ----
option(BUILD_TESTS "build unit tests" ON)
if(BUILD_TESTS)
  enable_testing()
  foreach(t test_http test_scheduler test_cache test_abr test_token_bucket test_db test_server test_peer stress_test)
    add_executable(${t} tests/${t}.cpp)
    target_link_libraries(${t} PRIVATE streamx_core)
    add_test(NAME ${t} COMMAND ${t})
    set_tests_properties(${t} PROPERTIES TIMEOUT 120)
  endforeach()
endif()

# demo programs (not tests): synchronization demo
add_executable(sync_demo tools/demos/sync_demo.cpp)
target_link_libraries(sync_demo PRIVATE Threads::Threads)

# cache comparison tool: same trace through LRU / LFU / ARC
add_executable(cache_sim tools/cache_sim.cpp)
target_link_libraries(cache_sim PRIVATE Threads::Threads)

# offline ABR comparison (rate / buffer / hysteresis / mpc over a bandwidth trace)
add_executable(abr_sim tools/abr_sim.cpp)
