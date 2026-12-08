include(FetchContent)

# Pin GoogleTest release for deterministic, reproducible test builds
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
    URL_HASH SHA256=f179ec217f9b3b3f3c6e8b02d3e7eda997b49e4ce26d6b235c9053bec9c0bf9f
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(googletest)

add_executable(martingale_tests
    test_smoke.cpp
    test_types.cpp
    test_order_trade.cpp
    test_price_level.cpp
    test_order_book.cpp
    test_matching_engine.cpp
    test_gateway_multi_instrument.cpp
    test_journal_and_market_data.cpp
    test_latency_recorder.cpp
    test_object_pool_and_flat_book.cpp
    test_market_simulator.cpp
    test_microstructure_metrics.cpp
    test_end_to_end_stress.cpp
)

target_link_libraries(martingale_tests
    PRIVATE
        martingale_core
        GTest::gtest_main
)

if(UNIX)
    target_sources(martingale_tests PRIVATE test_exchange_daemon.cpp)
    add_dependencies(martingale_tests martingale_server)
    target_compile_definitions(martingale_tests
        PRIVATE
            MARTINGALE_SERVER_BIN="$<TARGET_FILE:martingale_server>"
    )
endif()

include(GoogleTest)
gtest_discover_tests(martingale_tests)
