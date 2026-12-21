cmake_minimum_required(VERSION 3.16)
project(hft_sim CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# -O3 + native tuning for the hot path. Frame pointers kept so `perf` can profile.
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -fno-omit-frame-pointer -DNDEBUG")
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

find_package(Threads REQUIRED)
include_directories(${CMAKE_SOURCE_DIR}/include)

add_executable(exchange exchange/exchange_main.cpp)
target_link_libraries(exchange Threads::Threads)

add_executable(engine engine/engine_main.cpp)
target_link_libraries(engine Threads::Threads rt)

add_executable(oms_logger logger/oms_logger_main.cpp)
target_link_libraries(oms_logger Threads::Threads rt)

add_executable(unit_tests tests/unit_tests.cpp)
target_include_directories(unit_tests PRIVATE ${CMAKE_SOURCE_DIR}/exchange ${CMAKE_SOURCE_DIR}/engine)
target_link_libraries(unit_tests Threads::Threads)

add_executable(bench_ring tests/bench_ring.cpp)
target_link_libraries(bench_ring Threads::Threads)

# Optional kernel-bypass receive path (needs DPDK installed: pkg-config libdpdk).
option(WITH_DPDK "Build the DPDK market-data receiver" OFF)
if(WITH_DPDK)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(DPDK REQUIRED libdpdk)
  add_executable(dpdk_feed engine/dpdk_rx.cpp)
  target_include_directories(dpdk_feed PRIVATE ${DPDK_INCLUDE_DIRS} ${CMAKE_SOURCE_DIR}/engine)
  target_compile_options(dpdk_feed PRIVATE ${DPDK_CFLAGS_OTHER})
  target_link_libraries(dpdk_feed ${DPDK_LDFLAGS} Threads::Threads)
endif()

# Historical replay of real LOBSTER (Nasdaq) order-book data through the same feed handler / signals / forecaster.
add_executable(replay replay/replay_main.cpp)
target_include_directories(replay PRIVATE ${CMAKE_SOURCE_DIR}/engine)

# Maker (quoting) test on real LOBSTER data, queue position tracked from order IDs.
add_executable(maker_replay replay/maker_replay.cpp)
target_include_directories(maker_replay PRIVATE ${CMAKE_SOURCE_DIR}/engine)
