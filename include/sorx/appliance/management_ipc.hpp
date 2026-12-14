#pragma once

#include "sorx/appliance/host_tuning.hpp"
#include "sorx/protocol/sobp_v1.hpp"
#include "sorx/runtime.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace sorx::appliance {

inline constexpr std::uint32_t kManagementMagic = 0x5352584DU;  // "SRXM"
inline constexpr std::uint16_t kManagementVersion = 1U;
inline constexpr std::size_t kManagementHeaderBytes = 20U;
inline constexpr std::size_t kMaximumManagementPayloadBytes = 1'024U * 1'024U;

enum class ManagementOp : std::uint16_t {
    GetStatus = 1U,
    InspectRouter = 2U,
    SetVenueAdmin = 3U,
    SetKillSwitch = 4U,
    RequestShutdown = 5U,
};

enum class ManagementStatus : std::uint16_t {
    Ok = 0U,
    BadRequest = 1U,
    Rejected = 2U,
    InternalError = 3U,
};

class ManagementIpcError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct VenueLiveReadinessSnapshot final {
    VenueId venue{};
    std::string name;
    bool feed_ready{};
    bool order_entry_ready{};
    bool failed_closed{};
    MarketDataState adapter_market_data_state{MarketDataState::Snapshotting};
    OrderEntryState adapter_order_entry_state{OrderEntryState::Disconnected};
    std::uint64_t adjacency_generation{};
    std::uint64_t new_dispatches{};
    std::uint64_t cancel_dispatches{};
    std::uint16_t local_udp_port{};
    std::string last_error_detail;
};

struct ManagementStatusSnapshot final {
    protocol::sobp_v1::ApplianceStatus appliance_status{
        protocol::sobp_v1::ApplianceStatus::Bootstrapping};
    std::string account_id;
    std::string device_id;
    std::string route_critical_hash_hex;
    std::string ingress_endpoint;
    std::string management_endpoint;
    bool recovery_pending{true};
    bool routing_enabled{};
    bool kill_switch_active{};
    bool failed{};
    std::uint64_t rib_revision{};
    std::uint64_t candidate_table_generation{};
    std::uint64_t risk_generation{};
    std::uint64_t last_ingress_sequence{};
    std::uint64_t last_dispatch_attempt_id{};
    std::uint32_t active_parents{};
    std::uint32_t active_children{};
    std::uint32_t ambiguous_children{};
    std::uint32_t recovery_unreconciled_children{};
    std::size_t execution_dedup_capacity{};
    std::size_t execution_dedup_occupied{};
    std::size_t execution_dedup_reserved{};
    std::uint64_t execution_capacity_refusals{};
    HostTuningStatus host_tuning;
};

struct ManagementInspectSnapshot final {
    ManagementStatusSnapshot status;
    RouterControlSnapshot router;
    std::vector<VenueLiveReadinessSnapshot> venue_adapters;
};

struct ManagementAdminResult final {
    CommandReceipt receipt;
    std::uint64_t rib_revision{};
    std::uint64_t candidate_table_generation{};
    bool kill_switch_active{};
    bool routing_enabled{};
    std::string detail;
};

class IManagementHandler {
public:
    virtual ~IManagementHandler() = default;
    [[nodiscard]] virtual ManagementStatusSnapshot handle_get_status() = 0;
    [[nodiscard]] virtual ManagementInspectSnapshot handle_inspect_router() = 0;
    [[nodiscard]] virtual ManagementAdminResult handle_set_venue_admin(
        VenueId venue,
        AdminState state) = 0;
    [[nodiscard]] virtual ManagementAdminResult handle_set_kill_switch(
        bool active,
        std::string reason) = 0;
    virtual void handle_request_shutdown() = 0;
};

class ManagementServer final {
public:
    ManagementServer(std::string listen_endpoint, IManagementHandler& handler);
    ~ManagementServer();

    ManagementServer(const ManagementServer&) = delete;
    ManagementServer& operator=(const ManagementServer&) = delete;

    void start();
    void stop() noexcept;

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] std::string bound_endpoint() const;
    [[nodiscard]] std::uint16_t bound_port() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class ManagementClient final {
public:
    explicit ManagementClient(
        std::string endpoint,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5'000});

    [[nodiscard]] ManagementStatusSnapshot get_status() const;
    [[nodiscard]] ManagementInspectSnapshot inspect_router() const;
    [[nodiscard]] ManagementAdminResult set_venue_admin(
        VenueId venue,
        AdminState state) const;
    [[nodiscard]] ManagementAdminResult set_kill_switch(
        bool active,
        std::string_view reason = {}) const;
    void request_shutdown() const;

private:
    std::string endpoint_;
    std::chrono::milliseconds timeout_;
};

}  // namespace sorx::appliance
