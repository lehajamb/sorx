#pragma once

#include "sorx/appliance/host_tuning.hpp"
#include "sorx/protocol/sobp_v1.hpp"
#include "sorx/runtime.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sorx::appliance {

class SobpTransportError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct SobpIngressConfig final {
    std::string listen_endpoint;
    std::string expected_account_id;
    std::size_t max_active_parents{128U};
    std::size_t report_queue_capacity{2'048U};
    std::uint32_t default_venue_id{1U};
    std::uint16_t initial_normal_credits{64U};
    std::uint16_t initial_cancel_credits{64U};
    std::optional<std::uint32_t> io_cpu{};
    std::optional<std::uint32_t> socket_busy_poll_us{};
};

class SobpIngressServer final : public IParentReportSink {
public:
    SobpIngressServer(
        SorRuntime& runtime,
        SobpIngressConfig config,
        std::function<protocol::sobp_v1::ApplianceStatus()> status_provider = {});
    ~SobpIngressServer() override;

    SobpIngressServer(const SobpIngressServer&) = delete;
    SobpIngressServer& operator=(const SobpIngressServer&) = delete;

    void start();
    void stop() noexcept;

    void set_accepting_new_orders(bool accepting) noexcept;
    void notify_status_changed() noexcept;

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] std::string bound_endpoint() const;
    [[nodiscard]] std::uint16_t bound_port() const noexcept;
    [[nodiscard]] HostTuningOutcome io_affinity_outcome() const;
    [[nodiscard]] HostTuningOutcome busy_poll_outcome() const;

    void on_parent_report(const ParentReport& report) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Synchronous TCP SOBP v1 client used by CTest suites and the Dockerized MockX
// daemon client driver to exercise northbound order/cancel submission cleanly
// separated from the SRXM v1 local management endpoint.
class SobpClient final {
public:
    SobpClient(
        std::string endpoint,
        std::uint64_t session_id = 1U,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5'000});
    ~SobpClient();

    SobpClient(const SobpClient&) = delete;
    SobpClient& operator=(const SobpClient&) = delete;

    void connect_and_logon(
        std::string_view account_context,
        std::uint64_t client_instance_id = 1U,
        std::uint32_t heartbeat_interval_ms = 5'000U);
    void close() noexcept;

    [[nodiscard]] protocol::sobp_v1::Message send_new_order(
        std::uint64_t request_id,
        const protocol::sobp_v1::NewOrderPayload& payload);
    [[nodiscard]] protocol::sobp_v1::Message send_cancel_order(
        std::uint64_t request_id,
        const protocol::sobp_v1::CancelOrderPayload& payload);
    [[nodiscard]] protocol::sobp_v1::Message send_replace_order(
        std::uint64_t request_id,
        const protocol::sobp_v1::ReplaceOrderPayload& payload);
    [[nodiscard]] protocol::sobp_v1::Message send_mass_cancel(
        std::uint64_t request_id,
        const protocol::sobp_v1::MassCancelPayload& payload);
    void send_heartbeat();

    // Reads the next server frame (Execution, Status, DurableAck, Reject), or
    // returns std::nullopt on socket timeout.
    [[nodiscard]] std::optional<protocol::sobp_v1::Message> poll_message(
        std::chrono::milliseconds wait_timeout =
            std::chrono::milliseconds{500});

    [[nodiscard]] protocol::sobp_v1::ApplianceStatus last_status()
        const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sorx::appliance
