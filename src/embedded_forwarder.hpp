#pragma once

#include "sorx/dataplane/route_kernel.hpp"
#include "sorx/order_core.hpp"

namespace sorx::detail {

struct AppliedTransaction {
    bool command_accepted{true};
    bool idempotent_replay{};
    CommandError command_error{CommandError::None};
    std::span<const DeterministicRecord> records;
    std::span<const CoreEffect> effects;
    std::span<const ParentReport> reports;
    std::uint64_t dispatch_attempt_id{};
    bool rejected_before_mutation{};
};

struct ForwarderVenueSessionView final {
    VenueId venue{};
    bool published{};
    std::uint64_t session_epoch{1U};
    OrderEntryState state{OrderEntryState::Disconnected};
};

struct ForwarderAdjacencySlotView final {
    dataplane::BookSlotView slot{};
    bool session_intervened{};
    bool fresh{};
};

struct ForwarderControlView final {
    std::vector<ForwarderVenueSessionView> sessions;
    std::vector<ForwarderAdjacencySlotView> slots;
};

class EmbeddedForwarder final {
public:
    // Deterministic fixture constructor. Connectors must
    // inject the session/profile-resolved immutable factory below.
    EmbeddedForwarder(
        CoreConfiguration configuration,
        std::shared_ptr<const CandidateTable> candidates);
    EmbeddedForwarder(
        CoreConfiguration configuration,
        std::shared_ptr<const CandidateTable> candidates,
        std::shared_ptr<const adapters::WireIdentityFactory>
            wire_identity_factory);
    ~EmbeddedForwarder();

    EmbeddedForwarder(const EmbeddedForwarder&) = delete;
    EmbeddedForwarder& operator=(const EmbeddedForwarder&) = delete;
    EmbeddedForwarder(EmbeddedForwarder&&) noexcept;
    EmbeddedForwarder& operator=(EmbeddedForwarder&&) noexcept;

    [[nodiscard]] ApplyResult apply(const CoreEvent& event);
    // The owner reuses the result storage on the next apply.
    [[nodiscard]] AppliedTransaction apply_borrowed(const CoreEvent& event);
    // Evaluates routing at explicit observed_at_ns when nonzero, otherwise at
    // last_observation_time_ns() from the latest applied CoreEvent.
    [[nodiscard]] RouteTrace trace(
        const ParentOrder& order,
        std::uint64_t observed_at_ns = 0U) const;
    [[nodiscard]] SorSnapshot snapshot() const;
    [[nodiscard]] ForwarderControlView control_view(
        std::uint64_t observed_at_ns = 0U) const;
    [[nodiscard]] std::uint64_t last_observation_time_ns() const noexcept;

    // Canonical deterministic state reconstructed from committed bases and
    // deltas. It contains the forwarding checkpoint,
    // dedupe keys, pinned runtime views, sessions, reservations, and ID counters.
    [[nodiscard]] std::vector<std::byte> save_state() const;
    void save_state_into(std::vector<std::byte>& destination) const;
    [[nodiscard]] std::size_t maximum_saved_state_size() const;
    [[nodiscard]] std::size_t maximum_active_head_size() const;
    void save_active_head_into(std::vector<std::byte>& destination) const;
    [[nodiscard]] std::size_t completion_image_growth_bound() const noexcept;
    void restore_state(std::span<const std::byte> state);
    // Undo a forwarding transition against this owner's unchanged control configuration.
    void restore_committed_forwarding(std::span<const std::byte> state);
    void begin_transition() noexcept;
    void commit_transition() noexcept;
    void rollback_transition() noexcept;
    void rollback_forwarding_transition() noexcept;
    [[nodiscard]] const dataplane::RouteKernel& route_kernel() const noexcept;
    void begin_recovery();

    // Recovery may enable new routing only when every uncertain dispatch has
    // been reconciled. A configured venue can serve orders as soon as its own
    // control state is ready.
    [[nodiscard]] bool recovery_consistent(
        std::uint64_t observed_at_ns = 0U) const;
    [[nodiscard]] bool child_terminal(ChildOrderId id) const noexcept;
    void set_egress_credits(VenueId venue, std::uint32_t normal, std::uint32_t cancel);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sorx::detail

namespace sorx {

struct CoreReplayImage final {
    // One checksummed frame per input event. Each payload contains the
    // canonical ApplyResult followed by the canonical state image immediately
    // after that event, making decisions/accounting/effects/reports comparable
    // byte-for-byte at every replay step.
    std::vector<std::byte> outcome_transcript;
    std::vector<std::byte> final_state;

    friend bool operator==(const CoreReplayImage&, const CoreReplayImage&) = default;
};

class CoreTranscriptReplay final {
public:
    // Validates the complete transcript before applying its first event.
    static CoreReplayImage run(
        detail::EmbeddedForwarder& core,
        std::span<const CoreEvent> events);
    static CoreReplayImage run_encoded(
        detail::EmbeddedForwarder& core,
        std::span<const std::byte> transcript);
};

}  // namespace sorx
