#pragma once

#include "sorx/config.hpp"
#include "sorx/order_core.hpp"
#include "sorx/persistence/journal.hpp"

#include <cstddef>
#include <filesystem>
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

