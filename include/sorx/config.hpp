#pragma once

#include "sorx/order_core.hpp"
#include "sorx/route_rib.hpp"
#include "sorx/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sorx::config {

using Sha256Digest = std::array<std::uint8_t, 32>;

struct InstrumentConfiguration final {
    InstrumentId id{};
    std::string canonical_symbol;
    InstrumentRiskLimit risk;
};

struct VenueConfiguration final {
    VenueId id{};
    std::string name;
    AdminState admin_state{AdminState::Up};
    VenueRiskLimit risk;

    std::size_t market_data_ingress_capacity{};
    std::size_t order_entry_ingress_capacity{};
    std::size_t cancel_egress_capacity{};
    std::size_t normal_egress_capacity{};

    ChannelId market_data_channel_id{};
    ProfileId market_data_profile_id{};
    ProfileId order_entry_profile_id{};
    std::string market_data_profile;
    std::string market_data_session_identity;
    std::string order_entry_profile;
    std::string order_entry_session_identity;
    std::string dictionary_identity;
    std::string sender_comp_id;
    std::string target_comp_id;

    // Operational locators/endpoints are deliberately excluded from the
    // canonical route-critical digest so secret rotation or endpoint fail-over
    // does not invalidate journal replay identity.
    std::optional<std::string> credential_reference{};
    std::optional<std::string> market_data_endpoint{};
    std::optional<std::string> order_entry_endpoint{};
};

// Right-sized persistence bounds suitable for Embedded Linux / Verdin SoM
// (SPI FRAM + eMMC) as well as desktop/server WAL deployments.
struct PersistenceConfiguration final {
    std::string journal_path;
    std::optional<std::string> checkpoint_path;
    std::optional<std::string> commit_log_path;
    std::size_t commit_log_slots{1'024U};
    std::size_t cancel_reserved_slots{64U};
    std::size_t reconciliation_reserved_slots{32U};
};

struct DaemonConfiguration final {
    std::string ingress_listen;
    std::optional<std::string> metrics_listen;
};

struct ValidatedConfiguration final {
    std::uint32_t schema_version{};
    std::string account_id;
    std::optional<std::string> device_id;
    std::size_t ingress_capacity{};
    CoreConfiguration core;
    std::vector<InstrumentConfiguration> instruments;
    std::vector<VenueConfiguration> venues;
    std::vector<RouteConfig> routes;
    std::optional<PersistenceConfiguration> persistence;
    std::optional<DaemonConfiguration> daemon;
    Sha256Digest route_critical_hash{};
    std::string route_critical_hash_hex;
};

enum class ConfigurationErrorCode : std::uint8_t {
    Io,
    Syntax,
    UnknownSection,
    DuplicateSection,
    DuplicateField,
    UnknownField,
    MissingField,
    InvalidValue,
    DuplicateIdentity,
    UnmappedReference,
    InexactConversion,
    Overflow,
    RouteValidation,
};

struct ConfigurationError final {
    ConfigurationErrorCode code{ConfigurationErrorCode::Syntax};
    std::size_t line{};
    std::string section;
    std::string field;
    std::string message;
};

struct ConfigurationResult final {
    std::optional<ValidatedConfiguration> configuration;
    std::vector<ConfigurationError> errors;

    [[nodiscard]] explicit operator bool() const noexcept {
        return configuration.has_value() && errors.empty();
    }
};

class ConfigurationLoader final {
public:
    // Strict block-YAML v1 schema (`sorx_version: 1`):
    //   Root scalars: sorx_version, account_id, [device_id],
    //                 maximum_aggressive_venues, ingress_capacity,
    //                 risk_generation
    //   Optional mappings: persistence, daemon
    //   Required sequences: instruments, venues, routes
    // Keys and enum spellings are case-sensitive. Unknown keys, duplicate keys,
    // tabs, flow collections, and duplicate IDs fail closed with line/path
    // diagnostics.
    [[nodiscard]] static ConfigurationResult parse_yaml(std::string_view text);
    [[nodiscard]] static ConfigurationResult load_yaml_file(
        const std::filesystem::path& path);
};

[[nodiscard]] Sha256Digest compute_route_critical_hash(
    const ValidatedConfiguration& configuration);
[[nodiscard]] std::string sha256_hex(const Sha256Digest& digest);

}  // namespace sorx::config
