cmake_minimum_required(VERSION 3.16)
project(tierd LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "tierd uses perf_event_open, move_pages and /proc; it builds on Linux only")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra)

find_package(Threads REQUIRED)

add_library(tierd_core STATIC
  src/state/page_table.cpp
  src/signals/perf_sampler.cpp
  src/signals/idle_scanner.cpp
  src/signals/trace_io.cpp
  src/policy/registry.cpp
  src/policy/none.cpp
  src/policy/threshold.cpp
  src/policy/recency.cpp
  src/policy/topk.cpp
  src/policy/adaptive.cpp
  src/policy/pingpong.cpp
  src/actuator/numa_actuator.cpp
  src/actuator/shadow_actuator.cpp
  src/daemon/runner.cpp)
target_include_directories(tierd_core PUBLIC src)
target_link_libraries(tierd_core PUBLIC Threads::Threads)

add_executable(tierd src/daemon/main.cpp)
target_link_libraries(tierd PRIVATE tierd_core)

add_executable(gups bench/gups.c)
target_link_libraries(gups PRIVATE Threads::Threads m)

add_executable(tierhog bench/tierhog.c)

add_executable(memlat bench/memlat.c)
