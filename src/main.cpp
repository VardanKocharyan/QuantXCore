#include "QuantXCore/app/AppBootstrap.hpp"
#include "QuantXCore/config/AppConfig.hpp"

#include <chrono>
#include <csignal>
#include <exception>
#include <iostream>
#include <string_view>
#include <thread>

namespace {

volatile std::sig_atomic_t g_shutdown_requested = 0;

} // namespace

extern "C" {

static void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        g_shutdown_requested = 1;
    }
}

} // extern "C"

int main(int argc, char* argv[]) {
    try {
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

        QuantXCore::app::BootstrapOptions bootstrap_options;
        bootstrap_options.executable_dir = QuantXCore::app::resolve_executable_dir(argc, argv);

        auto bootstrap_result =
            QuantXCore::app::bootstrap_application(app_config, bootstrap_options);
        if (bootstrap_result.has_error()) {
            std::cerr << "[BOOTSTRAP:"
                      << QuantXCore::app::to_string_view(bootstrap_result.error->code)
                      << "] " << bootstrap_result.error->message << std::endl;
            return 1;
        }

        auto& runtime = *bootstrap_result.runtime;

        if (g_shutdown_requested != 0) {
            std::cout << "[Main] Shutdown signal received before engine start. Exiting cleanly."
                      << std::endl;
            return 0;
        }

        std::cout << "==========================================\n"
                  << "     Starting QuantXCore Trading Engine   \n"
                  << "==========================================\n"
                  << "[CONFIG CONFIRMED]\n"
                  << QuantXCore::app::format_startup_summary(
                         runtime.config(), parse_result.sources)
                  << "[BOOTSTRAP] " << runtime.oms_decision().message << std::endl;

        runtime.start();
        std::cout << "[Main] Engine started in "
                  << QuantXCore::config::to_string_view(runtime.config().mode)
                  << " mode on "
                  << QuantXCore::config::to_string_view(runtime.config().trading_config.market_type)
                  << " ("
                  << QuantXCore::config::to_string_view(runtime.config().trading_config.environment)
                  << ")." << std::endl;

        while (g_shutdown_requested == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        std::cout << "\n[Main] Shutdown signal received. Stopping QuantXCore..." << std::endl;
        runtime.stop();

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FATAL] Unhandled exception: " << e.what() << std::endl;
        return 1;
    } catch (...) {
        std::cerr << "[FATAL] Unhandled unknown exception." << std::endl;
        return 1;
    }
}
