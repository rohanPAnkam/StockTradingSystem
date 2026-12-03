cmake_minimum_required(VERSION 3.21)

project(ExchangeMatchingEngine
    VERSION 1.0.0
    DESCRIPTION "Simplified price-time priority exchange matching engine"
    LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(EXCHANGE_BUILD_TESTS       "Build unit and integration tests" ON)
option(EXCHANGE_BUILD_BENCHMARKS  "Build Google Benchmark micro-benchmarks" ON)
option(EXCHANGE_BUILD_TOOLS       "Build latency harness and market data apps" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Core library
# ---------------------------------------------------------------------------
add_library(exchange STATIC
    src/order_book.cpp
    src/fast_order_book.cpp
    src/md/messages.cpp
    src/md/publisher.cpp
    src/md/feed_handler.cpp)
add_library(exchange::exchange ALIAS exchange)
target_include_directories(exchange PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(exchange PUBLIC Threads::Threads)

function(exchange_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
endfunction()

exchange_enable_warnings(exchange)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(EXCHANGE_BUILD_TESTS)
    enable_testing()

    include(FetchContent)
    FetchContent_Declare(googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.15.2)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    add_executable(unit_tests
        tests/unit/test_small_vector.cpp
        tests/unit/test_messages.cpp
        tests/unit/test_order_book.cpp
        tests/unit/test_engine.cpp
        tests/unit/test_engine_behaviors.cpp)
    target_link_libraries(unit_tests PRIVATE exchange GTest::gtest_main)
    exchange_enable_warnings(unit_tests)
    add_test(NAME unit_tests COMMAND unit_tests)

    add_executable(integration_tests
        tests/integration/test_scenarios.cpp
        tests/integration/test_invariants.cpp
        tests/integration/test_engine_concurrency.cpp
        tests/integration/test_market_data.cpp
        tests/integration/test_market_data_recovery.cpp
        tests/integration/test_feed_handler.cpp)
    target_link_libraries(integration_tests PRIVATE exchange GTest::gtest_main)
    exchange_enable_warnings(integration_tests)
    add_test(NAME integration_tests COMMAND integration_tests)
endif()

# ---------------------------------------------------------------------------
# Benchmarks (Phase 3/5)
# ---------------------------------------------------------------------------
if(EXCHANGE_BUILD_BENCHMARKS)
    include(FetchContent)
    FetchContent_Declare(googlebenchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG        v1.9.1)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)

    add_executable(micro_benchmarks benchmarks/micro_benchmarks.cpp)
    target_link_libraries(micro_benchmarks PRIVATE exchange benchmark::benchmark)
    exchange_enable_warnings(micro_benchmarks)
endif()

# ---------------------------------------------------------------------------
# Standalone tools (Phase 3/5)
# ---------------------------------------------------------------------------
if(EXCHANGE_BUILD_TOOLS)
    add_executable(latency_bench tools/latency_bench.cpp)
    target_include_directories(latency_bench PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks)
    target_link_libraries(latency_bench PRIVATE exchange)
    exchange_enable_warnings(latency_bench)

    add_executable(md_publisher_demo tools/md_publisher_demo.cpp)
    target_link_libraries(md_publisher_demo PRIVATE exchange)
    exchange_enable_warnings(md_publisher_demo)

    add_executable(md_feed_handler tools/md_feed_handler.cpp)
    target_link_libraries(md_feed_handler PRIVATE exchange)
    exchange_enable_warnings(md_feed_handler)
endif()
