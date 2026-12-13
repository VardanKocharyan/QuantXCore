add_library(QuantXCore_app
    AppBootstrap.cpp
)

target_include_directories(QuantXCore_app PUBLIC
    ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(QuantXCore_app PUBLIC
    QuantXCore::data
    QuantXCore_alpha
    QuantXCore_risk
    QuantXCore_execution
    SQLite::SQLite3
)

target_compile_options(QuantXCore_app PRIVATE -Wpedantic)

add_library(QuantXCore::app ALIAS QuantXCore_app)
