#pragma once

#include "sorx/adapters/mockx_fix44.hpp"
#include "sorx/adapters/mockx_md_session.hpp"
#include "sorx/appliance/host_tuning.hpp"
#include "sorx/appliance/management_ipc.hpp"
#include "sorx/appliance/sobp_server.hpp"
#include "sorx/config.hpp"
#include "sorx/recorder/flight_recorder.hpp"
#include "sorx/runtime.hpp"
#include "sorx/telemetry/snapshot.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sorx::appliance {

class DaemonStartupError : public std::runtime_error {
public:
    DaemonStartupError(int exit_code, std::string message)
        : std::runtime_error(std::move(message)), exit_code_(exit_code) {}

    [[nodiscard]] int exit_code() const noexcept { return exit_code_; }

private:
    int exit_code_{78};
};

struct DaemonOrderEntrySendOutcome final {
    adapters::LocalDispatchState state{adapters::LocalDispatchState::Unknown};
    std::string detail;
};

// Protocol-neutral order-entry transport seam for deterministic in-process
// daemon lifecycle tests (runs identically with SORX_ENABLE_QUICKFIX ON/OFF).
struct DaemonOrderEntryTestTransport final {
    std::function<bool(std::string& error)> start;
    std::function<void()> stop;
    std::function<DaemonOrderEntrySendOutcome(
        const adapters::mockx::FixMessage& message)>
        send;
};

struct DaemonVenueTestSeams final {
    std::optional<DaemonOrderEntryTestTransport> order_entry_transport;
    bool disable_native_market_data{};
    std::function<bool()> permit_egress;
};

struct ResolvedDaemonVenueConfig final {
    config::VenueConfiguration venue;
    adapters::mockx::MockXFix44Config fix_profile;
    std::optional<adapters::MockXMdSessionConfig> market_data;
    bool has_live_order_entry{};
    std::filesystem::path quickfix_settings_file;
    std::uint64_t session_epoch{1U};
    std::chrono::nanoseconds maximum_quote_age{std::chrono::seconds{30}};
};

class IDaemonVenueSession {
public:
    virtual ~IDaemonVenueSession() = default;

    [[nodiscard]] virtual VenueId venue_id() const noexcept = 0;
    [[nodiscard]] virtual bool reconcile_recovered_children() = 0;
    [[nodiscard]] virtual bool start() = 0;
    virtual void begin_shutdown_cancel_drain() noexcept = 0;
    [[nodiscard]] virtual bool drain_pending_cancels(
        std::chrono::milliseconds timeout) noexcept = 0;
    virtual void stop() noexcept = 0;

    [[nodiscard]] virtual bool attempt_complete_recovery() = 0;
    [[nodiscard]] virtual bool failed() const noexcept = 0;
    [[nodiscard]] virtual VenueLiveReadinessSnapshot
    live_readiness() const = 0;

    // Test-only injection hooks (return false on production sessions).
    [[nodiscard]] virtual bool try_publish_test_market_data(
        adapters::MockXMdPublication publication) noexcept {
        static_cast<void>(publication);
        return false;
    }
    [[nodiscard]] virtual bool ingest_test_order_entry_state(
        OrderEntryState state) {
        static_cast<void>(state);
        return false;
    }
    [[nodiscard]] virtual bool ingest_test_fix_application(
        std::string_view message_type,
        std::uint64_t inbound_session_sequence,
        std::span<const adapters::mockx::FixField> fields) {
        static_cast<void>(message_type);
        static_cast<void>(inbound_session_sequence);
        static_cast<void>(fields);
        return false;
    }
};

using DaemonVenueFactory = std::function<std::unique_ptr<IDaemonVenueSession>(
    SorRuntime& runtime,
    const ResolvedDaemonVenueConfig& config)>;

struct DaemonOptions final {
    config::ValidatedConfiguration validated;
    std::filesystem::path ready_file_path{};
    DaemonVenueFactory live_order_entry_venue_factory{};
    // Optional in-memory/FRAM commit log override for deterministic tests.
    std::unique_ptr<recorder::ICommitLog> custom_commit_log{};
    std::map<VenueId, DaemonVenueTestSeams> venue_test_seams{};
};

[[nodiscard]] adapters::mockx::MockXFix44Config resolve_mockx_fix44_profile(
    std::string_view profile_name);

class SorDaemon final {
public:
    explicit SorDaemon(DaemonOptions options);
    ~SorDaemon();

    SorDaemon(const SorDaemon&) = delete;
    SorDaemon& operator=(const SorDaemon&) = delete;

    // Starts runtime, venue transports, management IPC, and northbound SOBP
    // listeners. Throws DaemonStartupError on fail-closed configuration/lock/IO
    // errors.
    void start();

    // Blocks until request_stop() is called or a fatal runtime error occurs,
    // then performs orderly shutdown (cancel drain + checkpoint/journal flush)
    // and returns the process exit code (0 on clean stop).
    [[nodiscard]] int wait_until_stopped();

    // Convenience wrapper: start() + wait_until_stopped().
    [[nodiscard]] int run();

    // Async-safe request to initiate orderly shutdown.
    void request_stop() noexcept;

    // Orderly idempotent teardown; safe to call multiple times.
    void stop() noexcept;

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] protocol::sobp_v1::ApplianceStatus appliance_status()
        const noexcept;
    [[nodiscard]] std::string bound_ingress_endpoint() const;
    [[nodiscard]] std::string bound_management_endpoint() const;
    [[nodiscard]] HostTuningStatus host_tuning_status() const;
    [[nodiscard]] const telemetry::SnapshotPublisher&
    telemetry_publisher() const noexcept;

    // Accessors for deterministic in-process CTest verification.
    [[nodiscard]] SorRuntime& runtime() noexcept;
    [[nodiscard]] IDaemonVenueSession* venue_session(
        VenueId venue) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sorx::appliance
