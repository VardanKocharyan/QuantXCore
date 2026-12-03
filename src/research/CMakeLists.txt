add_library(QuantXCore_research
    Observations.cpp
    Sampling.cpp
    Returns.cpp
    Gbm.cpp
)

add_library(QuantXCore::research ALIAS QuantXCore_research)

target_include_directories(QuantXCore_research PUBLIC
    ${PROJECT_SOURCE_DIR}/include
)
target_compile_features(QuantXCore_research PUBLIC cxx_std_20)
target_compile_options(QuantXCore_research PRIVATE -Wpedantic)
