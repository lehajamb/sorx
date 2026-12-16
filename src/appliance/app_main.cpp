#include "sorx/appliance/app_main.hpp"

#include "sorx/config.hpp"

#include <iostream>
#include <string>
#include <string_view>

namespace sorx::appliance {
namespace {

[[nodiscard]] std::string_view app_name(const AppKind kind) noexcept {
    switch (kind) {
        case AppKind::DataPlane: return "sorxd";
        case AppKind::ControlCli: return "sorxctl";
    }
    return "sorx";
}

void print_help(const AppKind kind) {
    const auto name = app_name(kind);
    if (kind == AppKind::DataPlane) {
        std::cout
            << "usage: " << name
            << " [--help] [--version] [--check-config PATH]"
            << " [--config PATH [--ready-file PATH]]\n"
            << "\n"
            << "Runs the live SORX router daemon (--config) or validates strict\n"
            << "SORX v1 YAML configuration offline (--check-config).\n";
        return;
    }
    std::cout
        << "usage: " << name << " [--help] [--version] [--check-config PATH]\n"
        << "\n"
        << "Validates strict SORX v1 YAML configuration and computes the\n"
        << "canonical SHA-256 route-critical digest without opening sockets.\n";
}

void print_config_errors(
    const std::string& path,
    const std::vector<config::ConfigurationError>& errors) {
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

[[nodiscard]] int check_config(
    const std::string_view name,
    const std::string& path) {
    const auto loaded = config::ConfigurationLoader::load_yaml_file(path);
    if (!loaded) {
        print_config_errors(path, loaded.errors);
        return 2;
    }
    const auto& cfg = *loaded.configuration;
    std::cout << name << ": valid sorx_version=" << cfg.schema_version
              << " account=" << cfg.account_id
              << " instruments=" << cfg.instruments.size()
              << " venues=" << cfg.venues.size()
              << " routes=" << cfg.routes.size()
              << " route_critical_sha256=" << cfg.route_critical_hash_hex
              << '\n';
    return 0;
}

}  // namespace

int run_appliance_app(
    const AppKind kind,
    const int argc,
    const char* const argv[]) {
    const auto name = app_name(kind);
    if (argc == 2 && std::string_view{argv[1]} == "--help") {
        print_help(kind);
        return 0;
    }
    if (argc == 2 && std::string_view{argv[1]} == "--version") {
        std::cout << name << ' ' << appliance_scaffold_version << '\n';
        return 0;
    }
    if (argc == 3 && std::string_view{argv[1]} == "--check-config") {
        return check_config(name, argv[2]);
    }
    if (argc > 1) {
        std::cerr << name << ": unsupported arguments\n";
        print_help(kind);
        return 64;
    }
    std::cerr
        << name
        << ": safe scaffold only; runtime activation is not implemented and no sockets were opened\n";
    return 78;
}

}  // namespace sorx::appliance
