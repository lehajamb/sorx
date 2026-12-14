#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "sorx/config.hpp"
#include "sorx/persistence/journal.hpp"
#include "sorx/route_rib.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

using sorx::AdminState;
using sorx::InstrumentId;
using sorx::Quantity;
using sorx::RouteRib;
using sorx::VenueId;
using sorx::config::ConfigurationErrorCode;
using sorx::config::ConfigurationLoader;
using sorx::config::ConfigurationResult;
using sorx::config::ValidatedConfiguration;

[[nodiscard]] std::string root_block() {
    return R"yaml(# Strict SORX v1 YAML test fixture
---
sorx_version: 1
device_id: SORX-VERDIN-TEST
account_id: ACCOUNT-ALPHA
maximum_aggressive_venues: 2
ingress_capacity: 1024
risk_generation: 7

persistence:
  journal_path: /var/lib/sorx/orders.journal
  checkpoint_path: /var/lib/sorx/orders.checkpoint
  commit_log_path: /dev/spidev0.0
  commit_log_slots: 512
  cancel_reserved_slots: 32
  reconciliation_reserved_slots: 16

daemon:
  ingress_listen: 0.0.0.0:19000
  metrics_listen: 127.0.0.1:9100

)yaml";
}

[[nodiscard]] std::string instruments_block() {
    return R"yaml(instruments:
  - id: 7
    symbol: ALPHA
    algorithm: price_priority
    allowed: true
    maximum_parent_quantity: 1000
    maximum_child_quantity: 500
    maximum_parent_notional: 10000000
    maximum_child_notional: 5000000
    minimum_price: 10
    maximum_price: 1000
    maximum_open_parents: 20
    maximum_open_children: 40
    maximum_gross_outstanding: 5000

)yaml";
}

[[nodiscard]] std::string venues_block(
    const std::string_view credential = "TPM2:SORX_MOCKX_A_KEY",
    const std::string_view endpoint = "203.0.113.10:19001") {
    return std::string{R"yaml(venues:
  - id: 1
    name: MOCKX-A
    admin_state: UP
    risk_allowed: true
    maximum_outstanding: 2000
    market_data_ingress_capacity: 256
    order_entry_ingress_capacity: 128
    cancel_egress_capacity: 32
    normal_egress_capacity: 64
    market_data_channel_id: 101
    market_data_profile_id: 201
    order_entry_profile_id: 301
    market_data_profile: MockXItchV1
    market_data_session: MD-A
    order_entry_profile: MockXFix44V1
    order_entry_session: FIX-A
    dictionary_identity: FIX44-MOCKX-2026
    sender_comp_id: SORX-A
    target_comp_id: MOCKX-A
    credential_reference: ")yaml"} +
           std::string{credential} +
           "\"\n    order_entry_endpoint: " + std::string{endpoint} +
           R"yaml(

  - id: 2
    name: MOCKX-B
    admin_state: UP
    risk_allowed: true
    maximum_outstanding: 2000
    market_data_ingress_capacity: 512
    order_entry_ingress_capacity: 256
    cancel_egress_capacity: 48
    normal_egress_capacity: 96
    market_data_channel_id: 102
    market_data_profile_id: 201
    order_entry_profile_id: 301
    market_data_profile: MockXItchV1
    market_data_session: MD-B
    order_entry_profile: MockXFix44V1
    order_entry_session: FIX-B
    dictionary_identity: FIX44-MOCKX-2026
    sender_comp_id: SORX-B
    target_comp_id: MOCKX-B

)yaml";
}

[[nodiscard]] std::string routes_block() {
    return R"yaml(routes:
  - instrument_id: 7
    venue_id: 1
    wire_symbol: ALPHA-A
    price_numerator: 1
    price_denominator: 1
    quantity_numerator: 1
    quantity_denominator: 1
    aggressive_ioc: true
    passive_gtc: true
    allocation_cap: 500
    aggressive_priority: 1
    passive_priority: 2
    configured_latency_ns: 100

  - instrument_id: 7
    venue_id: 2
    wire_symbol: ALPHA-B
    price_numerator: 1
    price_denominator: 1
    quantity_numerator: 1
    quantity_denominator: 1
    aggressive_ioc: true
    passive_gtc: true
    allocation_cap: 500
    aggressive_priority: 2
    passive_priority: 1
    configured_latency_ns: 200
)yaml";
}

[[nodiscard]] std::string valid_yaml(
    const std::string_view credential = "TPM2:SORX_MOCKX_A_KEY",
    const std::string_view endpoint = "203.0.113.10:19001") {
    return root_block() + instruments_block() +
           venues_block(credential, endpoint) + routes_block();
}

[[nodiscard]] std::string reordered_yaml() {
    return R"yaml(# Block order, comments, and quoting style do not affect canonical hash
routes:
  - instrument_id: 7
    venue_id: 2
    wire_symbol: "ALPHA-B"
    price_numerator: 1
    price_denominator: 1
    quantity_numerator: 1
    quantity_denominator: 1
    aggressive_ioc: true
    passive_gtc: true
    allocation_cap: 500
    aggressive_priority: 2
    passive_priority: 1
    configured_latency_ns: 200
  - instrument_id: 7
    venue_id: 1
    wire_symbol: "ALPHA-A"
    price_numerator: 1
    price_denominator: 1
    quantity_numerator: 1
    quantity_denominator: 1
    aggressive_ioc: true
    passive_gtc: true
    allocation_cap: 500
    aggressive_priority: 1
    passive_priority: 2
    configured_latency_ns: 100

risk_generation: 7
ingress_capacity: 1024
maximum_aggressive_venues: 2
account_id: "ACCOUNT-ALPHA"
sorx_version: 1

venues:
  - id: 2
    name: MOCKX-B
    admin_state: UP
    risk_allowed: true
    maximum_outstanding: 2000
    market_data_ingress_capacity: 512
    order_entry_ingress_capacity: 256
    cancel_egress_capacity: 48
    normal_egress_capacity: 96
    market_data_channel_id: 102
    market_data_profile_id: 201
    order_entry_profile_id: 301
    market_data_profile: MockXItchV1
    market_data_session: MD-B
    order_entry_profile: MockXFix44V1
    order_entry_session: FIX-B
    dictionary_identity: FIX44-MOCKX-2026
    sender_comp_id: SORX-B
    target_comp_id: MOCKX-B
  - id: 1
    name: MOCKX-A
    admin_state: UP
    risk_allowed: true
    maximum_outstanding: 2000
    market_data_ingress_capacity: 256
    order_entry_ingress_capacity: 128
    cancel_egress_capacity: 32
    normal_egress_capacity: 64
    market_data_channel_id: 101
    market_data_profile_id: 201
    order_entry_profile_id: 301
    market_data_profile: MockXItchV1
    market_data_session: MD-A
    order_entry_profile: MockXFix44V1
    order_entry_session: FIX-A
    dictionary_identity: FIX44-MOCKX-2026
    sender_comp_id: SORX-A
    target_comp_id: MOCKX-A

)yaml" + instruments_block();
}

[[nodiscard]] std::string replace_once(
    std::string input,
    const std::string_view before,
    const std::string_view after) {
    const auto position = input.find(before);
    assert(position != std::string::npos);
    input.replace(position, before.size(), after);
    return input;
}

[[nodiscard]] bool has_error(
    const ConfigurationResult& result,
    const ConfigurationErrorCode code) {
    return std::any_of(
        result.errors.begin(),
        result.errors.end(),
        [code](const auto& error) { return error.code == code; });
}

void expect_failure(
    const std::string& text,
    const ConfigurationErrorCode code) {
    const auto result = ConfigurationLoader::parse_yaml(text);
    assert(!result);
    assert(!result.configuration);
    assert(has_error(result, code));
}

[[nodiscard]] std::string hash_of(const ValidatedConfiguration& configuration) {
    return sorx::config::sha256_hex(
        sorx::config::compute_route_critical_hash(configuration));
}

void valid_parse_and_model_tests() {
    const auto parsed = ConfigurationLoader::parse_yaml(valid_yaml());
    assert(parsed);
    assert(parsed.errors.empty());
    const auto& configuration = *parsed.configuration;
    assert(configuration.core.algorithms.size() == 1U);
    assert(configuration.core.algorithms[0].instrument == InstrumentId{7U});
    assert(configuration.core.algorithms[0].algorithm == sorx::RoutingAlgorithm::PricePriority);

    const auto unassigned = ConfigurationLoader::parse_yaml(
        replace_once(valid_yaml(), "    algorithm: price_priority\n", ""));
    assert(unassigned && unassigned.configuration->core.algorithms.empty());
    assert(unassigned.configuration->routes.size() == configuration.routes.size());
    assert(hash_of(*unassigned.configuration) != hash_of(configuration));
    const auto adaptive = ConfigurationLoader::parse_yaml(
        replace_once(valid_yaml(), "algorithm: price_priority", "algorithm: adaptive"));
    assert(adaptive && adaptive.configuration->core.algorithms[0].algorithm ==
                           sorx::RoutingAlgorithm::Adaptive);
    assert(hash_of(*adaptive.configuration) != hash_of(configuration));
    expect_failure(replace_once(valid_yaml(), "algorithm: price_priority", "algorithm: unknown"),
                   ConfigurationErrorCode::InvalidValue);
    const auto capacities = ConfigurationLoader::parse_yaml(replace_once(
        valid_yaml(), "ingress_capacity: 1024", "ingress_capacity: 1024\nmaximum_active_parents: 2\n"
        "execution_dedup_capacity: 7\ncompleted_child_capacity: 0\ncompleted_parent_capacity: 3\n"
        "audit_payload_bytes: 4096"));
    assert(capacities);
    assert(capacities.configuration->core.capacities.parents == 2);
    assert(capacities.configuration->core.capacities.executions == 7);
    assert(capacities.configuration->core.capacities.archived_children == 0);
    assert(capacities.configuration->core.capacities.completed_parents == 3);
    assert(capacities.configuration->core.capacities.audit_payload_bytes == 4096);
    assert(configuration.core.capacities.audit_payload_bytes == 65'536);
    expect_failure(replace_once(valid_yaml(), "ingress_capacity: 1024",
                                "ingress_capacity: 1024\naudit_payload_bytes: 67108865"),
                   ConfigurationErrorCode::Overflow);
    assert(hash_of(*capacities.configuration) != hash_of(configuration));
    expect_failure(replace_once(valid_yaml(), "ingress_capacity: 1024",
                                "ingress_capacity: 1024\nmaximum_active_parents: 4097"),
                   ConfigurationErrorCode::Overflow);
    assert(configuration.schema_version == 1U);
    assert(configuration.device_id == "SORX-VERDIN-TEST");
    assert(configuration.account_id == "ACCOUNT-ALPHA");
    assert(configuration.ingress_capacity == 1024U);
    assert(configuration.core.maximum_aggressive_venues == 2U);
    assert(configuration.core.risk.generation == 7U);
    assert(configuration.persistence.has_value());
    assert(configuration.persistence->commit_log_slots == 512U);
    assert(configuration.persistence->cancel_reserved_slots == 32U);
    assert(configuration.persistence->reconciliation_reserved_slots == 16U);
    assert(configuration.daemon.has_value());
    assert(configuration.daemon->ingress_listen == "0.0.0.0:19000");
    assert(configuration.daemon->metrics_listen == "127.0.0.1:9100");
    assert(configuration.instruments.size() == 1U);
    assert(configuration.venues.size() == 2U);
    assert(configuration.routes.size() == 2U);
    assert(configuration.instruments[0].id == InstrumentId{7U});
    assert(configuration.instruments[0].canonical_symbol == "ALPHA");
    assert(configuration.venues[0].id == VenueId{1U});
    assert(configuration.venues[0].admin_state == AdminState::Up);
    assert(configuration.venues[0].cancel_egress_capacity == 32U);
    assert(configuration.venues[0].normal_egress_capacity == 64U);
    assert(configuration.venues[0].risk.maximum_outstanding == Quantity{2000U});
    assert(configuration.venues[0].credential_reference ==
           "TPM2:SORX_MOCKX_A_KEY");
    assert(configuration.venues[0].order_entry_endpoint ==
           "203.0.113.10:19001");
    assert(configuration.routes[0].instrument == InstrumentId{7U});
    assert(configuration.routes[0].venue == VenueId{1U});
    assert(configuration.routes[0].wire_symbol == "ALPHA-A");
    assert(configuration.route_critical_hash_hex.size() == 64U);
    assert(configuration.route_critical_hash_hex == hash_of(configuration));

    RouteRib rib;
    std::vector<sorx::RouteValidationError> errors;
    assert(rib.replace_all(configuration.routes, errors));
    assert(errors.empty());
    sorx::FibCompiler compiler;
    const auto candidates = compiler.compile(rib);
    assert(candidates->find(InstrumentId{7U}) != nullptr);
    assert(candidates->find(InstrumentId{7U})->candidates.size() == 2U);

    const auto missing_file = ConfigurationLoader::load_yaml_file(
        std::filesystem::path{"definitely-does-not-exist-sorx-config.yaml"});
    assert(!missing_file);
    assert(has_error(missing_file, ConfigurationErrorCode::Io));
}

void canonical_hash_and_journal_enforcement_tests() {
    const auto ordered = ConfigurationLoader::parse_yaml(valid_yaml());
    const auto reordered = ConfigurationLoader::parse_yaml(reordered_yaml());
    const auto rotated_operational = ConfigurationLoader::parse_yaml(
        valid_yaml("TPM2:ROTATED_SECRET", "203.0.113.99:19099"));
    assert(ordered);
    assert(reordered);
    assert(rotated_operational);
    assert(ordered.configuration->route_critical_hash ==
           reordered.configuration->route_critical_hash);
    assert(ordered.configuration->route_critical_hash ==
           rotated_operational.configuration->route_critical_hash);

    ValidatedConfiguration empty;
    assert(hash_of(empty) ==
           "76daafb778702b79c0f381379c1f6b84718480d2d6ab88ceb378c9695f0a59ec");

    const auto& baseline = *ordered.configuration;
    const auto baseline_hash = hash_of(baseline);
    assert(baseline_hash ==
           "53ec4ad64805f385e7d013d57e4e5f89a74b76f1673cdcef7f8bfff66f1aa197");
    auto assert_sensitive = [&baseline_hash](ValidatedConfiguration changed) {
        assert(hash_of(changed) != baseline_hash);
    };

    auto changed = baseline;
    changed.account_id = "ACCOUNT-BETA";
    assert_sensitive(changed);

    changed = baseline;
    changed.core.maximum_aggressive_venues = 1;
    assert_sensitive(changed);

    changed = baseline;
    changed.instruments[0].risk.maximum_parent_quantity = Quantity{998};
    assert_sensitive(changed);

    changed = baseline;
    changed.venues[0].admin_state = AdminState::Down;
    assert_sensitive(changed);

    changed = baseline;
    changed.venues[0].cancel_egress_capacity = 33;
    assert_sensitive(changed);

    changed = baseline;
    changed.venues[0].dictionary_identity = "FIX44-MOCKX-2027";
    assert_sensitive(changed);

    changed = baseline;
    changed.routes[0].wire_symbol = "ALPHA-A2";
    assert_sensitive(changed);

    changed = baseline;
    changed.routes[0].allocation_cap = Quantity{499};
    assert_sensitive(changed);

    // Journal header persists route_critical_hash and rejects mismatched recovery.
    const std::filesystem::path journal_path =
        std::filesystem::temp_directory_path() /
        "sorx_m2_yaml_route_hash_journal.bin";
    std::error_code ec;
    std::filesystem::remove(journal_path, ec);
    const auto make_header = [](const ValidatedConfiguration& cfg) {
        sorx::persistence::JournalHeader hdr{};
        hdr.schema_version = 1U;
        for (std::size_t i = 0U; i < cfg.route_critical_hash.size(); ++i) {
            hdr.route_critical_hash[i] =
                static_cast<std::byte>(cfg.route_critical_hash[i]);
        }
        hdr.account_context = cfg.account_id;
        return hdr;
    };
    const auto expected_hdr = make_header(baseline);
    {
        sorx::persistence::Journal writer(journal_path, expected_hdr);
        assert(writer.header() == expected_hdr);
    }
    {
        sorx::persistence::Journal matching(journal_path, expected_hdr);
        const auto replay = matching.replay();
        assert(replay.header == expected_hdr);
    }
    {
        auto altered_route = baseline;
        altered_route.routes[0].configured_latency_ns = 999U;
        altered_route.route_critical_hash =
            sorx::config::compute_route_critical_hash(altered_route);
        bool rejected = false;
        try {
            sorx::persistence::Journal mismatched(journal_path, make_header(altered_route));
            (void)mismatched;
        } catch (const sorx::persistence::IncompatibleJournal&) {
            rejected = true;
        }
        assert(rejected);
    }
    std::filesystem::remove(journal_path, ec);
}

void structural_rejection_tests() {
    // Legacy INI syntax fails closed immediately.
    expect_failure("[sorx]\nschema_version=1\n", ConfigurationErrorCode::Syntax);
    // Tabs fail closed.
    expect_failure(
        replace_once(valid_yaml(), "  - id: 7", "\t- id: 7"),
        ConfigurationErrorCode::Syntax);
    // Flow collections fail closed.
    expect_failure(
        replace_once(valid_yaml(), "symbol: ALPHA", "symbol: [ALPHA]"),
        ConfigurationErrorCode::Syntax);
    expect_failure(
        replace_once(
            valid_yaml(),
            "account_id: ACCOUNT-ALPHA",
            "account_id: ACCOUNT-ALPHA\naccount_id: SECOND"),
        ConfigurationErrorCode::DuplicateField);
    expect_failure(
        replace_once(
            valid_yaml(),
            "risk_generation: 7",
            "risk_generation: 7\nmystery_field: 1"),
        ConfigurationErrorCode::UnknownField);
    expect_failure(
        replace_once(
            valid_yaml(),
            "    dictionary_identity: FIX44-MOCKX-2026\n    sender_comp_id: SORX-A",
            "    sender_comp_id: SORX-A"),
        ConfigurationErrorCode::MissingField);
    expect_failure(
        valid_yaml() + "\ndaemon:\n  ingress_listen: 0.0.0.0:19001\n",
        ConfigurationErrorCode::DuplicateSection);
    expect_failure(
        valid_yaml() + "\nnetwork:\n  value: 1\n",
        ConfigurationErrorCode::UnknownSection);
    expect_failure(
        replace_once(valid_yaml(), "risk_allowed: true", "risk_allowed: TRUE"),
        ConfigurationErrorCode::InvalidValue);
    expect_failure(
        replace_once(
            valid_yaml(), "ingress_capacity: 1024", "ingress_capacity: 0"),
        ConfigurationErrorCode::InvalidValue);
    // Starved normal commit_log_slots fails closed.
    expect_failure(
        replace_once(
            valid_yaml(), "commit_log_slots: 512", "commit_log_slots: 48"),
        ConfigurationErrorCode::InvalidValue);
}

void semantic_rejection_tests() {
    expect_failure(
        replace_once(valid_yaml(), "venue_id: 2", "venue_id: 99"),
        ConfigurationErrorCode::UnmappedReference);
    expect_failure(
        replace_once(
            valid_yaml(), "price_denominator: 1", "price_denominator: 3"),
        ConfigurationErrorCode::InexactConversion);
    expect_failure(
        replace_once(
            valid_yaml(), "quantity_denominator: 1", "quantity_denominator: 3"),
        ConfigurationErrorCode::InexactConversion);
    expect_failure(
        replace_once(
            valid_yaml(),
            "maximum_parent_quantity: 1000",
            "maximum_parent_quantity: 18446744073709551616"),
        ConfigurationErrorCode::Overflow);
    expect_failure(
        replace_once(
            valid_yaml(),
            "maximum_price: 1000",
            "maximum_price: 9223372036854775807"),
        ConfigurationErrorCode::Overflow);
    expect_failure(
        replace_once(
            valid_yaml(),
            "order_entry_session: FIX-B",
            "order_entry_session: FIX-A"),
        ConfigurationErrorCode::DuplicateIdentity);
    expect_failure(
        replace_once(
            valid_yaml(),
            "    aggressive_ioc: true\n    passive_gtc: true",
            "    aggressive_ioc: false\n    passive_gtc: false"),
        ConfigurationErrorCode::InvalidValue);
    expect_failure(
        replace_once(
            valid_yaml(), "allocation_cap: 500", "allocation_cap: 501"),
        ConfigurationErrorCode::InvalidValue);
}

void operational_daemon_and_venue_extension_tests() {
    const auto baseline = ConfigurationLoader::parse_yaml(valid_yaml());
    assert(baseline);
    const std::string expanded_yaml = replace_once(
        replace_once(
            replace_once(
                valid_yaml(),
                "  metrics_listen: 127.0.0.1:9100\n",
                "  metrics_listen: 127.0.0.1:9100\n"
                "  management_listen: 127.0.0.1:9101\n"
                "  state_directory: /var/lib/sorx/state\n"
                "  coordinator_cpu: 2\n"
                "  io_cpu: 3\n"
                "  socket_busy_poll_us: 50\n"
                "  shutdown_drain_timeout_ms: 1500\n"),
            "    order_entry_endpoint: 203.0.113.10:19001\n",
            "    market_data_endpoint: 239.0.0.1:18000\n"
            "    order_entry_endpoint: 203.0.113.10:19001\n"
            "    glimpse_endpoint: 127.0.0.1:18001\n"
            "    glimpse_username: GLIMP\n"
            "    glimpse_password_env: SORX_TEST_GLIMPSE_PW\n"
            "    multicast_interface: 0.0.0.0\n"
            "    maximum_quote_age_ms: 5000\n"
            "    quickfix_settings_path: /etc/sorx/venue-a.cfg\n"
            "    quickfix_store_path: /var/lib/sorx/qf-a\n"
            "    quickfix_dictionary_path: /etc/sorx/FIX44.xml\n"
            "    order_entry_session_epoch: 3\n"),
        "    configured_latency_ns: 100\n",
        "    configured_latency_ns: 100\n"
        "    market_data_locate: 42\n");
    const auto expanded = ConfigurationLoader::parse_yaml(expanded_yaml);
    assert(expanded);
    assert(expanded.configuration->route_critical_hash ==
           baseline.configuration->route_critical_hash);
    assert(expanded.configuration->daemon->management_listen == "127.0.0.1:9101");
    assert(expanded.configuration->daemon->coordinator_cpu == 2U);
    assert(expanded.configuration->daemon->io_cpu == 3U);
    assert(expanded.configuration->daemon->socket_busy_poll_us == 50U);
    assert(expanded.configuration->daemon->shutdown_drain_timeout_ms == 1500U);
    assert(expanded.configuration->venues[0].glimpse_endpoint == "127.0.0.1:18001");
    assert(expanded.configuration->venues[0].order_entry_session_epoch == 3U);
    assert(expanded.configuration->route_bindings.size() == 1U);
    assert(expanded.configuration->route_bindings[0].market_data_locate == 42U);

    // Ephemeral port :0 is allowed on listen endpoints (including multiple 127.0.0.1:0).
    const auto ephemeral = ConfigurationLoader::parse_yaml(replace_once(
        valid_yaml(),
        "  ingress_listen: 0.0.0.0:19000\n  metrics_listen: 127.0.0.1:9100\n",
        "  ingress_listen: 127.0.0.1:0\n  management_listen: 127.0.0.1:0\n"));
    assert(ephemeral);

    // Non-loopback management_listen must fail closed.
    expect_failure(
        replace_once(
            valid_yaml(),
            "  metrics_listen: 127.0.0.1:9100\n",
            "  metrics_listen: 127.0.0.1:9100\n  management_listen: 0.0.0.0:9101\n"),
        ConfigurationErrorCode::InvalidValue);

    // Duplicate fixed management_listen / metrics_listen must fail closed.
    expect_failure(
        replace_once(
            valid_yaml(),
            "  metrics_listen: 127.0.0.1:9100\n",
            "  metrics_listen: 127.0.0.1:9100\n  management_listen: 127.0.0.1:9100\n"),
        ConfigurationErrorCode::DuplicateIdentity);

    // Setting both glimpse_password and glimpse_password_env must fail closed.
    expect_failure(
        replace_once(
            valid_yaml(),
            "    order_entry_endpoint: 203.0.113.10:19001\n",
            "    order_entry_endpoint: 203.0.113.10:19001\n"
            "    glimpse_password: SECRET\n"
            "    glimpse_password_env: SECRET_ENV\n"),
        ConfigurationErrorCode::InvalidValue);
}

}  // namespace

int main() {
    valid_parse_and_model_tests();
    canonical_hash_and_journal_enforcement_tests();
    structural_rejection_tests();
    semantic_rejection_tests();
    operational_daemon_and_venue_extension_tests();
    return 0;
}
