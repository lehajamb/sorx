#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/appliance/app_main.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>

#ifndef SORX_SOURCE_DIR
#error "SORX_SOURCE_DIR must identify the source tree"
#endif

int main() {
    namespace fs = std::filesystem;
    using namespace sorx::appliance;

    const fs::path verdin_cfg =
        fs::path{SORX_SOURCE_DIR} / "configs" / "appliance" /
        "sorx-verdin.yaml";
    const fs::path multi_mockx_cfg =
        fs::path{SORX_SOURCE_DIR} / "configs" / "multi_mockx" / "sorx.yaml";

    const std::string verdin_str = verdin_cfg.string();
    const std::string multi_str = multi_mockx_cfg.string();

    const char* const sorxd_check[]{
        "sorxd",
        "--check-config",
        verdin_str.c_str(),
    };
    assert(run_appliance_app(AppKind::DataPlane, 3, sorxd_check) == 0);

    const char* const sorxctl_check[]{
        "sorxctl",
        "--check-config",
        multi_str.c_str(),
    };
    assert(run_appliance_app(AppKind::ControlCli, 3, sorxctl_check) == 0);

    // Retired --migrate-ini flag must be rejected as unsupported arguments (64).
    const char* const retired_migrate[]{
        "sorxctl",
        "--migrate-ini",
        "legacy.ini",
        "out.yaml",
    };
    assert(run_appliance_app(AppKind::ControlCli, 4, retired_migrate) == 64);

    // Invalid YAML fails closed with exit code 2.
    const fs::path bad_cfg =
        fs::temp_directory_path() / "sorxctl_invalid_config_test.yaml";
    {
        std::ofstream out(bad_cfg, std::ios::binary | std::ios::trunc);
        assert(out);
        out << "sorx_version: 1\nunknown_field: 42\n";
    }
    const std::string bad_str = bad_cfg.string();
    const char* const bad_check[]{
        "sorxctl",
        "--check-config",
        bad_str.c_str(),
    };
    assert(run_appliance_app(AppKind::ControlCli, 3, bad_check) == 2);

    const char* const sorxd_help[]{"sorxd", "--help"};
    assert(run_appliance_app(AppKind::DataPlane, 2, sorxd_help) == 0);

    const char* const sorxd_no_args[]{"sorxd"};
    assert(run_appliance_app(AppKind::DataPlane, 1, sorxd_no_args) == 78);

    std::error_code ec;
    fs::remove(bad_cfg, ec);
    return 0;
}
