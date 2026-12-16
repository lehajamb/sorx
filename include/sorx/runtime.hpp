#pragma once

#include "sorx/book_view.hpp"
#include "sorx/config.hpp"
#include "sorx/order_core.hpp"
#include "sorx/persistence/journal.hpp"

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace sorx {

namespace recorder { class ICommitLog; }

enum class CommandStatus : std::uint8_t {
    Accepted,
    Rejected,
};

struct CommandReceipt final {
    CommandStatus status{CommandStatus::Rejected};
    std::uint64_t ingress_sequence{};
    std::uint64_t journal_record_id{};
    CommandError error{CommandError::None};
    bool idempotent_replay{};

    [[nodiscard]] bool accepted() const noexcept {
        return status == CommandStatus::Accepted;
    }
};

class IParentReportSink {
public:
    virtual ~IParentReportSink() = default;
    virtual void on_parent_report(const ParentReport& report) = 0;
};

struct RuntimeConfiguration final {
    config::ValidatedConfiguration validated;
    std::filesystem::path journal_path;
    std::filesystem::path checkpoint_path;
    std::size_t checkpoint_interval_batches{64U};
    std::function<void()> on_coordinator_thread_start{};
};

struct InstrumentControlSnapshot final {
    InstrumentId instrument{};
    std::string canonical_symbol;
    RoutingAlgorithm algorithm{RoutingAlgorithm::Unassigned};
    InstrumentRiskLimit risk;
    Quantity gross_outstanding{};
    std::uint64_t open_parents{};
    std::uint64_t open_children{};
};

struct ForwardingAdjacencySlotSnapshot final {
    InstrumentId instrument{};
    VenueId venue{};
    std::uint64_t adjacency_generation{};
    std::uint64_t source_health_generation{};
    MarketDataState market_data_state{MarketDataState::Snapshotting};
    OrderEntryState order_entry_state{OrderEntryState::Disconnected};
    EgressState egress_state{EgressState::Ready};
    InstrumentState instrument_state{InstrumentState::Unknown};
    bool has_book{};
    bool source_healthy{};
    bool fresh{};
    bool session_intervened{};
    bool risk_allowed{};
    std::uint64_t book_recovery_generation{};
    std::uint64_t book_next_sequence{};
    std::size_t bid_count{};
    std::size_t ask_count{};
    Price best_bid_price{};
    Quantity best_bid_quantity{};
    Price best_ask_price{};
    Quantity best_ask_quantity{};
    std::array<md::Level, md::kMaxDepthLevels> bids{};
    std::array<md::Level, md::kMaxDepthLevels> asks{};
    std::uint32_t normal_tx_credits{};
    std::uint32_t cancel_reserved_tx_credits{};
};

struct VenueControlSnapshot final {
    VenueId venue{};
    std::string name;
    AdminState configured_admin_state{AdminState::Up};
    AdminState active_rib_admin_state{AdminState::Up};
    VenueRiskLimit risk;
    Quantity outstanding{};
    bool session_published{};
    std::uint64_t session_epoch{1U};
    OrderEntryState coordinator_order_entry_state{OrderEntryState::Disconnected};
    std::size_t pending_normal_egress{};
    std::size_t pending_cancel_egress{};
    std::size_t available_normal_egress_credits{};
    std::size_t available_cancel_egress_credits{};
};

struct RouterControlSnapshot final {
    std::uint64_t observation_time_ns{};
    std::uint64_t last_ingress_sequence{};
    std::uint64_t last_dispatch_attempt_id{};
    std::uint64_t rib_revision{};
    std::uint64_t candidate_table_generation{};
    std::uint64_t candidate_table_source_rib_revision{};
    std::uint64_t risk_generation{};
    bool recovery_pending{true};
    std::size_t recovery_unreconciled_children{};
    bool routing_enabled{};
    bool kill_switch{};
    bool failed{};
    std::size_t execution_dedup_capacity{};
    std::size_t execution_dedup_occupied{};
    std::size_t execution_dedup_reserved{};
    std::uint64_t execution_capacity_refusals{};
    std::vector<RouteConfig> rib_routes;
    std::vector<CandidateSet> fib_entries;
    std::vector<InstrumentControlSnapshot> instruments;
    std::vector<VenueControlSnapshot> venues;
    std::vector<ForwardingAdjacencySlotSnapshot> adjacency_slots;
    std::vector<ParentSnapshot> parents;
    std::vector<ChildSnapshot> children;
};

using AdapterEventPayload = std::variant<
    RuntimeViewPublishedEvent,
    OrderEntrySessionEvent,
    LocalDispatchEvent,
    ExecutionReportEvent,
    DispatchTimeoutEvent,
    ReconciliationEvent>;

class SorRuntime final {
    struct Impl;
public:
    // One consumer owns this buffer for the lifetime of its venue connection.
    // Both message kinds keep their own pre-sized wire fields between polls.
    class EgressBuffer final {
    public:
        EgressBuffer(const EgressBuffer&) = delete;
        EgressBuffer& operator=(const EgressBuffer&) = delete;
    private:
        friend class SorRuntime;
        EgressBuffer(const Impl* runtime, VenueId venue, std::size_t symbol_length);
        const Impl* runtime_;
        VenueId venue_;
        CoreEffect new_order_{DispatchNewEffect{}};
        CoreEffect cancel_{DispatchCancelEffect{}};
    };

    SorRuntime(RuntimeConfiguration configuration) = delete;
    SorRuntime(
        RuntimeConfiguration configuration,
        std::shared_ptr<const adapters::WireIdentityFactory>
            wire_identity_factory);
    // An exclusively owned recorder stores complete transitions. Its medium
    // must survive the runtime. An explicit checkpoint_path is optional.
    SorRuntime(RuntimeConfiguration configuration,
               std::shared_ptr<const adapters::WireIdentityFactory> wire_identity_factory,
               std::unique_ptr<recorder::ICommitLog> transition_log);
    ~SorRuntime();

    SorRuntime(const SorRuntime&) = delete;
    SorRuntime& operator=(const SorRuntime&) = delete;
    SorRuntime(SorRuntime&&) noexcept;
    SorRuntime& operator=(SorRuntime&&) noexcept;

    [[nodiscard]] CommandReceipt submit(
        const ParentOrder& order,
        std::uint64_t observation_time_ns = 0U);
    [[nodiscard]] CommandReceipt cancel(
        ParentOrderId parent,
        std::uint64_t observation_time_ns = 0U);
    [[nodiscard]] CommandReceipt replace(
        const ParentReplace& replacement,
        std::uint64_t observation_time_ns = 0U);

    // Evaluates routing and quote freshness at the coordinator's current
    // monotonic time ("now", clamped >= the latest committed event timestamp).
    // Offline transcript/checkpoint replay on EmbeddedForwarder evaluates trace()
    // against the recorded CoreEvent observation_time_ns instead.
    [[nodiscard]] RouteTrace trace(const ParentOrder& order) const;
    [[nodiscard]] SorSnapshot inspect() const;
    [[nodiscard]] RouterControlSnapshot inspect_control() const;

    // Reports are delivered by a dedicated worker. A referenced sink must
    // outlive this runtime or be detached with clear_report_sink() before its
    // destruction. Both methods are barriers with respect to prior reports.
    void set_report_sink(IParentReportSink& sink);
    void clear_report_sink();

    [[nodiscard]] CommandReceipt set_venue_admin(
        VenueId venue,
        AdminState state);
    [[nodiscard]] CommandReceipt set_kill_switch(
        bool active,
        std::string reason);

    // Adapters publish immutable protocol-neutral events. The event and every
    // resulting core transition are durable before effects or reports escape.
    [[nodiscard]] bool publish(
        AdapterEventPayload event,
        std::uint64_t observation_time_ns = 0U);

    // A returned dispatch has a durable DispatchStarted record. Cancel/risk-off
    // traffic is always drained before new/replacement traffic for that venue.
    // The owning convenience overload may allocate when it copies wire fields.
    [[nodiscard]] std::optional<CoreEffect> poll_egress(VenueId venue);
    [[nodiscard]] EgressBuffer prepare_egress(VenueId venue) const;
    // Returns nullptr for an empty queue. A successful poll borrows its result
    // from buffer until the next successful poll or destruction of that buffer.
    [[nodiscard]] const CoreEffect* poll_egress_into(EgressBuffer& buffer);
    // Cancel-only poll used during orderly daemon shutdown so pending cancels
    // drain without transmitting queued unsent new/replacement dispatches.
    [[nodiscard]] const CoreEffect* poll_cancel_egress_into(EgressBuffer& buffer);
    [[nodiscard]] std::size_t pending_cancel_egress_count() const;
    [[nodiscard]] std::size_t pending_cancel_egress_count(VenueId venue) const;
    [[nodiscard]] bool flush_checkpoint();

    // Startup remains recovery-only until every caller-performed reconciliation
    // is complete and the accounting/market gates are known consistent.
    [[nodiscard]] bool complete_recovery();
    [[nodiscard]] bool recovery_pending() const;
    [[nodiscard]] bool failed() const;
    [[nodiscard]] std::uint64_t report_callback_failures() const;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace sorx

