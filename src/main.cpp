#include "QuantXCore/app/AppBootstrap.hpp"
#include "QuantXCore/config/AppConfig.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <string_view>
#include <thread>

namespace {

std::atomic<bool> g_running{true};

void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        g_running.store(false, std::memory_order_relaxed);
    }
}

} // namespace

int main(int argc, char* argv[]) {
    const std::string_view program_name =
        (argc > 0 && argv != nullptr && argv[0] != nullptr && argv[0][0] != '\0')
            ? std::string_view(argv[0])
            : std::string_view("quantxcore");

    // Parse CLI arguments and process environment BEFORE any .env file is ever loaded.
    // Explicitly opt into ProcessEnvLookup{} so precedence is:
    //   CLI arguments > process environment > defaults.
    const auto parse_result = QuantXCore::config::parse_app_config(
        argc, argv, QuantXCore::config::ProcessEnvLookup{});

    if (parse_result.help_requested()) {
        std::cout << QuantXCore::config::format_app_config_usage(program_name);
        return 0;
    }

    if (parse_result.has_error()) {
        std::cerr << "[CONFIG] " << parse_result.error->message << "\n"
                  << "Use '--help' for usage information." << std::endl;
        return 1;
    }

    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    const auto& app_config = *parse_result.config;

    std::cout << "==========================================\n"
              << "      Starting QuantXCore Live Bot        \n"
              << "==========================================\n"
              << "[CONFIG CONFIRMED]\n"
              << QuantXCore::app::format_startup_summary(app_config, parse_result.sources)
              << std::endl;

    QuantXCore::app::BootstrapOptions bootstrap_options;
    bootstrap_options.executable_dir = QuantXCore::app::resolve_executable_dir(argc, argv);

    auto bootstrap_result =
        QuantXCore::app::bootstrap_application(app_config, bootstrap_options);
    if (bootstrap_result.has_error()) {
        std::cerr << "[CONFIG] " << bootstrap_result.error->message << std::endl;
        return 1;
    }

    auto& runtime = *bootstrap_result.runtime;
    std::cout << "[CONFIG] " << runtime.oms_decision().message << std::endl;

    runtime.start();
    std::cout << "[Main] Engine started in "
              << QuantXCore::config::to_string_view(runtime.config().mode)
              << " mode on "
              << QuantXCore::config::to_string_view(runtime.config().trading_config.market_type)
              << " ("
              << QuantXCore::config::to_string_view(runtime.config().trading_config.environment)
              << ")." << std::endl;

    while (g_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    std::cout << "\n[Main] Shutdown signal received. Stopping QuantXCore..." << std::endl;
    runtime.stop();

    return 0;
}
