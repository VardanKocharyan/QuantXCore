# Build subdirectories
add_subdirectory(data)
add_subdirectory(alpha)
add_subdirectory(risk)
add_subdirectory(execution)
add_subdirectory(app)
add_subdirectory(portfolio)
add_subdirectory(analytics)
add_subdirectory(research)

# Main executable
add_executable(quantxcore
    main.cpp
)

target_link_libraries(quantxcore PRIVATE
    QuantXCore::app
)

target_compile_options(quantxcore PRIVATE -Wpedantic)

install(TARGETS quantxcore DESTINATION bin)
