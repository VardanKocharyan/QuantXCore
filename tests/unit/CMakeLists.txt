option(
    QUANTXCORE_ENABLE_LIVE_BINANCE_TESTS
    "Build and register live Binance REST integration tests"
    OFF
)

add_executable(quantxcore_unit_tests
    config_loader_test.cpp
    trading_config_test.cpp
    market_event_test.cpp
    binance_event_parser_test.cpp
    csv_tick_parser_test.cpp
    data_parser_test.cpp
    #redis_streamer_test.cpp
    alpha_strategy_test.cpp
    alpha_engine_test.cpp
    rsi_strategy_test.cpp
    binance_rest_snapshot_parser_test.cpp
    binance_rest_tls_test.cpp
    binance_streamer_test.cpp
    orderbook_test.cpp
    binance_oms_test.cpp
    binance_oms_balance_test.cpp
    binance_oms_order_parser_test.cpp
    binance_oms_tls_test.cpp
    custom_endpoint_validation_test.cpp
    rest_oms_request_validation_test.cpp
    http_timeout_cancellation_test.cpp
    http_retry_rate_limit_test.cpp
    performance_analytics_test.cpp
    live_engine_test.cpp
    database_manager_test.cpp
)
target_include_directories(quantxcore_unit_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(quantxcore_unit_tests PRIVATE
    QuantXCore_data
    QuantXCore_alpha
    QuantXCore_execution
    QuantXCore_analytics
    SQLite::SQLite3
    gtest
    gtest_main
)

include(GoogleTest)
gtest_discover_tests(quantxcore_unit_tests)

if(QUANTXCORE_ENABLE_LIVE_BINANCE_TESTS)
    add_executable(binance_rest_integration_test
        binance_rest_test.cpp
    )
    target_include_directories(binance_rest_integration_test PRIVATE
        ${CMAKE_SOURCE_DIR}/include
    )
    target_link_libraries(binance_rest_integration_test PRIVATE
        QuantXCore_data
        gtest
        gtest_main
    )
    gtest_discover_tests(binance_rest_integration_test)
endif()

# Backtest Engine unit test target
add_executable(backtest_engine_test backtest_engine_test.cpp)
target_include_directories(backtest_engine_test PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(backtest_engine_test PRIVATE
    QuantXCore_execution
    QuantXCore_data
    QuantXCore_alpha
    QuantXCore_risk
    QuantXCore_analytics
    gtest
    gtest_main
)

target_sources(quantxcore_unit_tests PRIVATE
    orderbook_sync_test.cpp
)

gtest_discover_tests(backtest_engine_test)

add_executable(research_foundation_test research_foundation_test.cpp)
target_link_libraries(research_foundation_test PRIVATE QuantXCore::research gtest gtest_main)
gtest_discover_tests(research_foundation_test)

add_executable(research_returns_test research_returns_test.cpp)
target_link_libraries(research_returns_test PRIVATE QuantXCore::research gtest gtest_main)
target_compile_options(research_returns_test PRIVATE -Wpedantic)
gtest_discover_tests(research_returns_test)

add_executable(research_gbm_test research_gbm_test.cpp)
target_link_libraries(research_gbm_test PRIVATE QuantXCore::research gtest gtest_main)
target_compile_options(research_gbm_test PRIVATE -Wpedantic)
gtest_discover_tests(research_gbm_test)

add_executable(research_gbm_scenarios_test research_gbm_scenarios_test.cpp)
target_link_libraries(research_gbm_scenarios_test PRIVATE QuantXCore::research gtest gtest_main)
target_compile_options(research_gbm_scenarios_test PRIVATE -Wpedantic)
gtest_discover_tests(research_gbm_scenarios_test)

add_executable(binance_endpoints_test binance_endpoints_test.cpp)
target_include_directories(binance_endpoints_test PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(binance_endpoints_test PRIVATE
    gtest
    gtest_main
)
target_compile_options(binance_endpoints_test PRIVATE -Wpedantic)
gtest_discover_tests(binance_endpoints_test)

add_executable(app_config_test app_config_test.cpp)
target_include_directories(app_config_test PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(app_config_test PRIVATE
    gtest
    gtest_main
)
target_compile_options(app_config_test PRIVATE -Wpedantic)
gtest_discover_tests(app_config_test)

add_executable(app_bootstrap_test app_bootstrap_test.cpp)
target_include_directories(app_bootstrap_test PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(app_bootstrap_test PRIVATE
    QuantXCore::app
    gtest
    gtest_main
)
target_compile_options(app_bootstrap_test PRIVATE -Wpedantic)
gtest_discover_tests(app_bootstrap_test)

if(UNIX)
    add_executable(main_cli_test main_cli_test.cpp)
    target_compile_definitions(main_cli_test PRIVATE
        QUANTXCORE_EXE_PATH="$<TARGET_FILE:quantxcore>"
    )
    target_link_libraries(main_cli_test PRIVATE
        gtest
        gtest_main
    )
    target_compile_options(main_cli_test PRIVATE -Wpedantic)
    add_dependencies(main_cli_test quantxcore)
    gtest_discover_tests(main_cli_test)
endif()

add_executable(tls_utils_test tls_utils_test.cpp)
target_include_directories(tls_utils_test PRIVATE
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(tls_utils_test PRIVATE
    Boost::headers
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    gtest
    gtest_main
)
target_compile_options(tls_utils_test PRIVATE -Wpedantic)
gtest_discover_tests(tls_utils_test)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(
        NAME check_balance_unit_tests
        COMMAND ${Python3_EXECUTABLE} -B -m unittest discover
            -s ${CMAKE_CURRENT_SOURCE_DIR}
            -p test_check_balance.py
            -v
    )
    set_tests_properties(check_balance_unit_tests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
else()
    message(WARNING "Python3 interpreter not found; check_balance_unit_tests will not be registered with CTest.")
endif()
