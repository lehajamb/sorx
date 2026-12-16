#include "sorx/appliance/app_main.hpp"
#include "sorx/appliance/daemon.hpp"
#if defined(SORX_HAS_QUICKFIX)
#include "sorx/appliance/quickfix_daemon_venue.hpp"
#endif
#include "sorx/config.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

volatile std::sig_atomic_t g_stop_signal = 0;

extern "C" void handle_posix_stop_signal(int) noexcept {
    g_stop_signal = 1;
}

#ifdef _WIN32
BOOL WINAPI handle_console_ctrl(const DWORD ctrl_type) noexcept {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_stop_signal = 1;
            return TRUE;
        default:
            return FALSE;
    }
}
#endif

void print_config_errors(
    const std::string& path,
    const std::vector<sorx::config::ConfigurationError>& errors) {
    for (const auto& error : errors) {
        std::cerr << path;
        if (error.line != 0U) {
            std::cerr << ':' << error.line;
        }
        if (!error.section.empty()) {
            std::cerr << " [" << error.section;
            if (!error.field.empty()) {
                std::cerr << '.' << error.field;
            }
            std::cerr << ']';
        }
        std::cerr << ": " << error.message << '\n';
    }
}

[[nodiscard]] int run_live_daemon(
    const std::string& config_path,
    const std::filesystem::path& ready_file_path) {
#if defined(SIGPIPE)
    (void)std::signal(SIGPIPE, SIG_IGN);
#endif
    (void)std::signal(SIGINT, handle_posix_stop_signal);
    (void)std::signal(SIGTERM, handle_posix_stop_signal);
#ifdef _WIN32
    (void)::SetConsoleCtrlHandler(handle_console_ctrl, TRUE);
#endif

    const auto loaded =
        sorx::config::ConfigurationLoader::load_yaml_file(config_path);
    if (!loaded) {
        print_config_errors(config_path, loaded.errors);
        return 2;
    }

    sorx::appliance::DaemonOptions options;
    options.validated = *loaded.configuration;
    options.ready_file_path = ready_file_path;
#if defined(SORX_HAS_QUICKFIX)
    options.live_order_entry_venue_factory =
        sorx::appliance::make_quickfix_daemon_venue_factory();
#endif

    try {
        sorx::appliance::SorDaemon daemon(std::move(options));
        daemon.start();
        std::cout << "sorxd: started account=" << loaded.configuration->account_id
                  << " ingress=" << daemon.bound_ingress_endpoint();
        const auto mgmt = daemon.bound_management_endpoint();
        if (!mgmt.empty()) {
            std::cout << " management=" << mgmt;
        }
        std::cout << " route_critical_sha256="
                  << loaded.configuration->route_critical_hash_hex
                  << std::endl;

        std::atomic<bool> watcher_done{false};
        std::thread signal_watcher([&daemon, &watcher_done]() noexcept {
            while (!watcher_done.load(std::memory_order_acquire)) {
                if (g_stop_signal != 0) {
                    daemon.request_stop();
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
        });

        const int rc = daemon.wait_until_stopped();
        watcher_done.store(true, std::memory_order_release);
        if (signal_watcher.joinable()) {
            signal_watcher.join();
        }
        return rc;
    } catch (const sorx::appliance::DaemonStartupError& ex) {
        std::cerr << "sorxd: " << ex.what() << '\n';
        return ex.exit_code();
    } catch (const std::exception& ex) {
        std::cerr << "sorxd: fatal error: " << ex.what() << '\n';
        return 70;
    }
}

}  // namespace

int main(const int argc, const char* const argv[]) {
    std::string config_path;
    std::filesystem::path ready_file_path;
    bool has_config = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--config" && i + 1 < argc && !has_config) {
            config_path = argv[++i];
            has_config = true;
        } else if (
            arg == "--ready-file" && i + 1 < argc && ready_file_path.empty()) {
            ready_file_path = std::filesystem::path{argv[++i]};
        } else if (has_config || !ready_file_path.empty()) {
            const char* const invalid[]{"sorxd", "--invalid"};
            return sorx::appliance::run_appliance_app(
                sorx::appliance::AppKind::DataPlane, 2, invalid);
        } else {
            return sorx::appliance::run_appliance_app(
                sorx::appliance::AppKind::DataPlane, argc, argv);
        }
    }

    if (has_config) {
        return run_live_daemon(config_path, ready_file_path);
    }
    if (!ready_file_path.empty()) {
        const char* const invalid[]{"sorxd", "--invalid"};
        return sorx::appliance::run_appliance_app(
            sorx::appliance::AppKind::DataPlane, 2, invalid);
    }
    return sorx::appliance::run_appliance_app(
        sorx::appliance::AppKind::DataPlane, argc, argv);
}
