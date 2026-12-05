#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/fastpath/cancel_pipeline.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <span>

namespace {

std::atomic<std::uint64_t> allocation_calls{};

}  // namespace

void* operator new(const std::size_t size) {
    allocation_calls.fetch_add(1U, std::memory_order_relaxed);
    if (void* const value = std::malloc(size == 0U ? 1U : size)) {
        return value;
    }
    throw std::bad_alloc{};
}

void* operator new[](const std::size_t size) {
    allocation_calls.fetch_add(1U, std::memory_order_relaxed);
    if (void* const value = std::malloc(size == 0U ? 1U : size)) {
        return value;
    }
    throw std::bad_alloc{};
}

void operator delete(void* const value) noexcept { std::free(value); }
void operator delete[](void* const value) noexcept { std::free(value); }
void operator delete(void* const value, const std::size_t) noexcept {
    std::free(value);
}
void operator delete[](void* const value, const std::size_t) noexcept {
    std::free(value);
}

namespace {

using namespace sorx;
using namespace sorx::fastpath;

constexpr VenueId kVenue{7U};
constexpr ParentOrderId kParent{200U};
constexpr ChildOrderId kChild{300U};
constexpr std::uint64_t kAccountContext = 17U;
constexpr std::uint64_t kOwnershipGeneration = 9U;
constexpr std::uint64_t kVenueSessionId = 33U;
constexpr std::uint64_t kVenueSessionEpoch = 5U;
constexpr std::uint64_t kLeadershipEpoch = 11U;
constexpr std::uint64_t kConfigurationGeneration = 13U;

void put_u32(
    const std::span<std::byte> destination,
    const std::size_t offset,
    const std::uint32_t value) noexcept {
    destination[offset] = static_cast<std::byte>((value >> 24U) & 0xffU);
    destination[offset + 1U] = static_cast<std::byte>((value >> 16U) & 0xffU);
    destination[offset + 2U] = static_cast<std::byte>((value >> 8U) & 0xffU);
    destination[offset + 3U] = static_cast<std::byte>(value & 0xffU);
}

void put_u64(
    const std::span<std::byte> destination,
    const std::size_t offset,
    const std::uint64_t value) noexcept {
    for (std::size_t index{}; index < 8U; ++index) {
        const unsigned shift = static_cast<unsigned>((7U - index) * 8U);
        destination[offset + index] =
            static_cast<std::byte>((value >> shift) & 0xffU);
    }
}

[[nodiscard]] ActiveChildSnapshot working_child() noexcept {
    ActiveChildSnapshot child;
    child.account_context_id = kAccountContext;
    child.parent_order_id = kParent;
    child.child_id = kChild;
    child.venue_id = kVenue;
    child.venue_session_id = kVenueSessionId;
    child.venue_session_epoch = kVenueSessionEpoch;
    child.ownership_generation = kOwnershipGeneration;
    child.last_dispatch_attempt_id = 100U;
    child.wire_identity.size = 4U;
    child.wire_identity.bytes[0] = std::byte{'O'};
    child.wire_identity.bytes[1] = std::byte{'I'};
    child.wire_identity.bytes[2] = std::byte{'D'};
    child.wire_identity.bytes[3] = std::byte{'1'};
    child.state = ActiveChildState::Working;
    assert(child.valid());
    return child;
}

[[nodiscard]] CancelCommand cancel_command(
    const std::uint64_t request_id = 400U,
    const std::uint64_t sequence = 1U,
    const CancelRequestKind kind = CancelRequestKind::Cancel) noexcept {
    return CancelCommand{
        request_id,
        sequence,
        2U,
        kAccountContext,
        kParent,
        kChild,
        kVenue,
        kOwnershipGeneration,
        kVenueSessionId,
        kVenueSessionEpoch,
        19U,
        kind,
    };
}

[[nodiscard]] CancelRequestMetadata metadata(
    const std::uint64_t sequence = 1'000U) noexcept {
    return {sequence, 50U};
}

class DeterministicCancelEncoder final : public INativeCancelFrameEncoder {
public:
    [[nodiscard]] FrameEncodeResult encode_cancel(
        const CancelCommand& command,
        const ActiveChildSnapshot& child,
        const std::uint64_t dispatch_attempt_id,
        const std::span<std::byte> destination) noexcept override {
        constexpr std::size_t kFixedSize = 38U;
        ++calls;
        if (fail) {
            return {FrameEncodeStatus::Failed, 0U};
        }
        const std::size_t required = kFixedSize + child.wire_identity.size;
        if (!command.valid() || !child.valid() || dispatch_attempt_id == 0U) {
            return {FrameEncodeStatus::InvalidInput, 0U};
        }
        if (required > destination.size()) {
            return {FrameEncodeStatus::BufferTooSmall, 0U};
        }
        destination[0] = std::byte{'C'};
        put_u32(destination, 1U, command.venue_id.value());
        put_u64(destination, 5U, command.child_id.value());
        put_u64(destination, 13U, dispatch_attempt_id);
        put_u64(destination, 21U, child.venue_session_id);
        put_u64(destination, 29U, child.venue_session_epoch);
        destination[37U] = static_cast<std::byte>(child.wire_identity.size);
        std::copy_n(
            child.wire_identity.bytes.begin(),
            child.wire_identity.size,
            destination.begin() + kFixedSize);
        return {
            FrameEncodeStatus::Encoded,
            static_cast<std::uint16_t>(required),
        };
    }

    bool fail{false};
    std::uint64_t calls{0U};
};

class FixedCancelQueue final : public ICancelTxQueue {
public:
    [[nodiscard]] std::size_t cancel_available_approx() const noexcept override {
        return force_cancel_full ? 0U : entries.size() - size;
    }

    [[nodiscard]] bool try_enqueue_cancel(
        const EncodedFrame& frame,
        const recorder::CommitSeq commit_seq) noexcept override {
        ++enqueue_calls;
        if (force_enqueue_failure || size == entries.size() || !frame.valid() ||
            commit_seq == recorder::kInvalidCommitSeq ||
            frame.dispatch_class != DispatchClass::CancelOrReconcile) {
            return false;
        }
        entries[size++] =
            AuthorizedFrame{frame, commit_seq, recorder::DurabilityLane::Cancel};
        return true;
    }

    std::array<AuthorizedFrame, 8U> entries{};
    std::size_t size{0U};
    std::uint64_t enqueue_calls{0U};
    bool normal_ring_full{true};
    bool force_cancel_full{false};
    bool force_enqueue_failure{false};
};

class FixedOwnership final : public IActiveChildOwnership {
public:
    explicit FixedOwnership(const ActiveChildSnapshot& initial) noexcept
        : child(initial) {}

    [[nodiscard]] OwnershipLookupResult lookup(
        const ChildOrderId child_id) const noexcept override {
        ++lookup_calls;
        if (unavailable) {
            return {OwnershipLookupStatus::Unavailable, {}};
        }
        if (!present || child_id != child.child_id) {
            return {OwnershipLookupStatus::NotFound, {}};
        }
        return {OwnershipLookupStatus::Found, child};
    }

    [[nodiscard]] OwnershipTransitionStatus mark_cancel_pending(
        const CancelPendingTransition& transition) noexcept override {
        ++transition_calls;
        last_transition = transition;
        if (forced_transition != OwnershipTransitionStatus::Marked) {
            return forced_transition;
        }
        if (!present || transition.expected.child_id != child.child_id ||
            transition.expected.parent_order_id != child.parent_order_id ||
            transition.expected.venue_id != child.venue_id ||
            transition.expected.ownership_generation != child.ownership_generation ||
            transition.expected.venue_session_id != child.venue_session_id ||
            transition.expected.venue_session_epoch != child.venue_session_epoch ||
            transition.expected.last_dispatch_attempt_id !=
                child.last_dispatch_attempt_id ||
            transition.expected.state != child.state ||
            transition.dispatch_attempt_id <= child.last_dispatch_attempt_id) {
            return OwnershipTransitionStatus::StaleSnapshot;
        }
        if (child.state == ActiveChildState::Terminal ||
            child.state == ActiveChildState::Reconciled) {
            return OwnershipTransitionStatus::Terminal;
        }
        if (child.state == ActiveChildState::CancelPending &&
            child.pending_client_request_id == transition.client_request_id &&
            child.pending_client_sequence == transition.client_sequence &&
            child.pending_client_session_epoch == transition.client_session_epoch) {
            return OwnershipTransitionStatus::AlreadyPendingSame;
        }
        child.state = ActiveChildState::CancelPending;
        child.pending_client_request_id = transition.client_request_id;
        child.pending_client_sequence = transition.client_sequence;
        child.pending_client_session_epoch = transition.client_session_epoch;
        child.pending_cancel_attempt_id = transition.dispatch_attempt_id;
        child.last_dispatch_attempt_id = transition.dispatch_attempt_id;
        assert(child.valid());
        return OwnershipTransitionStatus::Marked;
    }

    mutable std::uint64_t lookup_calls{0U};
    std::uint64_t transition_calls{0U};
    ActiveChildSnapshot child{};
    CancelPendingTransition last_transition{};
    OwnershipTransitionStatus forced_transition{OwnershipTransitionStatus::Marked};
    bool present{true};
    bool unavailable{false};
};

class CountingCommitLog final : public recorder::ICommitLog {
public:
    explicit CountingCommitLog(recorder::ICommitLog& inner) noexcept
        : inner_(&inner) {}

    [[nodiscard]] recorder::CommitStatus try_commit_sync(
        const recorder::DurabilityLane lane,
        const std::uint64_t producer_sequence,
        const std::uint64_t leadership_epoch,
        const std::uint64_t configuration_generation,
        const std::span<const std::byte> intent_bytes,
        recorder::CommitReceipt& receipt) noexcept override {
        ++commit_calls;
        const recorder::CommitStatus status = inner_->try_commit_sync(
            lane,
            producer_sequence,
            leadership_epoch,
            configuration_generation,
            intent_bytes,
            receipt);
        if (corrupt_returned_receipt &&
            status == recorder::CommitStatus::Committed) {
            receipt.payload_crc32c ^= 1U;
        }
        return status;
    }

    [[nodiscard]] recorder::CommitSeq durable_high_water()
        const noexcept override {
        return inner_->durable_high_water();
    }

    [[nodiscard]] recorder::ReadStatus read_intent(
        const recorder::CommitSeq seq,
        const std::span<std::byte> destination,
        std::size_t& actual_size,
        recorder::CommitReceipt& receipt) const noexcept override {
        return inner_->read_intent(seq, destination, actual_size, receipt);
    }

    [[nodiscard]] recorder::ReplayStatus replay(
        const recorder::ReplayRange range,
        recorder::ICommitReplaySink& sink) const noexcept override {
        return inner_->replay(range, sink);
    }

    [[nodiscard]] recorder::AcknowledgeStatus acknowledge(
        const recorder::CommitSeq through) noexcept override {
        return inner_->acknowledge(through);
    }

    [[nodiscard]] bool captures_tca_batches() const noexcept override {
        return inner_->captures_tca_batches();
    }

    void export_tca_batch(
        const recorder::CommitReceipt& receipt,
        const recorder::DurableBatch& batch) noexcept override {
        inner_->export_tca_batch(receipt, batch);
    }

    [[nodiscard]] recorder::CommitLogMetadata metadata() const noexcept override {
        return inner_->metadata();
    }

    std::uint64_t commit_calls{0U};
    bool corrupt_returned_receipt{false};

private:
    recorder::ICommitLog* inner_{nullptr};
};

struct Fixture final {
    explicit Fixture(const std::uint64_t first_attempt = 101U)
        : store({64U, 16U, 4U, true}),
          commit_log(store),
          ownership(working_child()),
          attempts(first_attempt, 1'000U),
          policy{kLeadershipEpoch, kConfigurationGeneration},
          pipeline(commit_log, ownership, attempts, registry, policy) {
        assert(registry.bind({kVenue, &queue, &encoder}));
        registry.seal();
    }

    recorder::InMemoryCommitLog store;
    CountingCommitLog commit_log;
    FixedOwnership ownership;
    BoundedDispatchAttemptSource attempts;
    FixedCancelQueue queue;
    DeterministicCancelEncoder encoder;
    FixedCancelVenueRegistry registry;
    DispatchPipelinePolicy policy;
    CancelPipeline pipeline;
};

void assert_record_ends_with_frame(
    const recorder::DurableBatch& batch,
    const EncodedFrame& frame) {
    assert(batch.record_count() == 1U);
    const auto record = batch.record(0U);
    assert(record.has_value());
    assert(record->type == kCancelDispatchRecordType);
    assert(record->version == kCancelDispatchRecordVersion);
    assert(record->payload.size() >= frame.size);
    const auto suffix = record->payload.last(frame.size);
    assert(std::equal(suffix.begin(), suffix.end(), frame.bytes().begin()));
}

void test_success_is_atomic_allocation_free_and_uses_reserved_lane() {
    Fixture fixture;
    // Saturate normal commit capacity completely (64 - 16 - 4 = 44 normal slots)
    // and verify cancel still commits via reserved cancel capacity!
    const std::array filler{std::byte{0x11U}};
    for (std::uint64_t seq = 1U; seq <= 44U; ++seq) {
        recorder::CommitReceipt r{};
        assert(fixture.store.try_commit_sync(
                   recorder::DurabilityLane::Normal,
                   seq,
                   kLeadershipEpoch,
                   kConfigurationGeneration,
                   filler,
                   r) == recorder::CommitStatus::Committed);
    }
    recorder::CommitReceipt blocked{};
    assert(fixture.store.try_commit_sync(
               recorder::DurabilityLane::Normal,
               45U,
               kLeadershipEpoch,
               kConfigurationGeneration,
               filler,
               blocked) == recorder::CommitStatus::CapacityReserved);

    assert(fixture.queue.normal_ring_full);
    const std::uint64_t allocations_before =
        allocation_calls.load(std::memory_order_relaxed);
    const CancelPipelineResult result =
        fixture.pipeline.try_cancel(cancel_command(), metadata());
    const std::uint64_t allocations_after =
        allocation_calls.load(std::memory_order_relaxed);

    assert(allocations_after == allocations_before);
    assert(result.enqueued());
    assert(result.committed_intent_bytes == kCancelCommitIntentBytes);
    assert(result.committed_intent_bytes <=
           recorder::kHotPathCommitIntentMaxBytes);
    assert(result.dispatch_attempt_id == 101U);
    assert(fixture.commit_log.commit_calls == 1U);
    assert(fixture.ownership.transition_calls == 1U);
    assert(fixture.ownership.child.state == ActiveChildState::CancelPending);
    assert(fixture.ownership.child.pending_cancel_attempt_id == 101U);
    assert(fixture.queue.enqueue_calls == 1U);
    assert(fixture.queue.size == 1U);

    const AuthorizedFrame& authorized = fixture.queue.entries[0U];
    assert(authorized.frame.dispatch_class == DispatchClass::CancelOrReconcile);
    assert(authorized.frame.storage[0] == std::byte{'C'});
    assert(authorized.frame.dispatch_attempt_id == 101U);
    assert(authorized.commit_seq == result.receipt.commit_seq);
    assert(authorized.commit_seq <= fixture.store.durable_high_water());
    assert(result.receipt.lane == recorder::DurabilityLane::Cancel);

    recorder::DurableBatch recorded;
    recorder::CommitReceipt recorded_receipt;
    assert(fixture.store.read_tca_batch(
               result.receipt.commit_seq, recorded, recorded_receipt) ==
           recorder::ReadStatus::Ok);
    assert(recorded.lane() == recorder::DurabilityLane::Cancel);
    assert(recorded.producer_sequence() == metadata().producer_sequence);
    assert_record_ends_with_frame(recorded, authorized.frame);
}

void test_duplicate_is_idempotent_and_retry_gets_new_recorded_attempt() {
    Fixture fixture;
    const CancelCommand initial = cancel_command();
    const CancelPipelineResult first =
        fixture.pipeline.try_cancel(initial, metadata());
    assert(first.enqueued());

    const std::uint64_t next_before_duplicate = fixture.attempts.next_candidate();
    const CancelPipelineResult duplicate =
        fixture.pipeline.try_cancel(initial, metadata());
    assert(duplicate.status == CancelPipelineStatus::DuplicateAlreadyPending);
    assert(duplicate.dispatch_attempt_id == first.dispatch_attempt_id);
    assert(fixture.attempts.next_candidate() == next_before_duplicate);
    assert(fixture.commit_log.commit_calls == 1U);
    assert(fixture.queue.size == 1U);

    const CancelCommand retry = cancel_command(401U, 2U, CancelRequestKind::Retry);
    const CancelPipelineResult retried =
        fixture.pipeline.try_cancel(retry, metadata(1'001U));
    assert(retried.enqueued());
    assert(retried.dispatch_attempt_id == 102U);
    assert(retried.dispatch_attempt_id != first.dispatch_attempt_id);
    assert(retried.receipt.commit_seq != first.receipt.commit_seq);
    assert(fixture.commit_log.commit_calls == 2U);
    assert(fixture.queue.size == 2U);

    const CancelPipelineResult retry_duplicate =
        fixture.pipeline.try_cancel(retry, metadata(1'001U));
    assert(retry_duplicate.status ==
           CancelPipelineStatus::DuplicateAlreadyPending);
    assert(retry_duplicate.dispatch_attempt_id == 102U);
    assert(fixture.commit_log.commit_calls == 2U);
    assert(fixture.queue.size == 2U);
}

void test_forged_ownership_and_stale_attempts_fail_closed() {
    {
        Fixture fixture;
        CancelCommand forged = cancel_command();
        forged.parent_order_id = ParentOrderId{999U};
        const CancelPipelineResult result =
            fixture.pipeline.try_cancel(forged, metadata());
        assert(result.status == CancelPipelineStatus::OwnershipMismatch);
        assert(fixture.commit_log.commit_calls == 0U);
        assert(fixture.ownership.transition_calls == 0U);
        assert(fixture.queue.enqueue_calls == 0U);
        assert(fixture.attempts.next_candidate() == 101U);
    }
    {
        Fixture fixture(100U);
        const CancelPipelineResult result =
            fixture.pipeline.try_cancel(cancel_command(), metadata());
        assert(result.status == CancelPipelineStatus::AttemptUnavailable);
        assert(fixture.commit_log.commit_calls == 0U);
        assert(fixture.ownership.transition_calls == 0U);
        assert(fixture.queue.enqueue_calls == 0U);
    }
    {
        Fixture fixture;
        fixture.queue.force_cancel_full = true;
        const CancelPipelineResult result =
            fixture.pipeline.try_cancel(cancel_command(), metadata());
        assert(result.status == CancelPipelineStatus::CancelQueueFull);
        assert(fixture.attempts.next_candidate() == 101U);
        assert(fixture.commit_log.commit_calls == 0U);
    }
}

void test_no_queue_handoff_without_valid_receipt_or_state_transition() {
    Fixture fixture;
    fixture.commit_log.corrupt_returned_receipt = true;
    const CancelPipelineResult result =
        fixture.pipeline.try_cancel(cancel_command(), metadata());
    assert(result.status == CancelPipelineStatus::CommitReceiptInvalid);
    assert(result.recovery.required);
    assert(result.recovery.applied_phase == CancelRecoveryPhase::DurableOnly);
    assert(fixture.pipeline.fail_stopped());
    assert(fixture.commit_log.commit_calls == 1U);
    assert(fixture.ownership.transition_calls == 0U);
    assert(fixture.ownership.child.state == ActiveChildState::Working);
    assert(fixture.queue.enqueue_calls == 0U);
    assert(fixture.queue.size == 0U);
    const CancelPipelineResult stopped =
        fixture.pipeline.try_cancel(cancel_command(), metadata(1'001U));
    assert(stopped.status == CancelPipelineStatus::FailStopped);
    assert(stopped.recovery == fixture.pipeline.recovery_requirement());
    assert(fixture.commit_log.commit_calls == 1U);
}

void test_transition_or_enqueue_race_never_creates_unauthorized_tx() {
    {
        Fixture fixture;
        fixture.ownership.forced_transition =
            OwnershipTransitionStatus::StaleSnapshot;
        const CancelPipelineResult result =
            fixture.pipeline.try_cancel(cancel_command(), metadata());
        assert(result.status ==
               CancelPipelineStatus::OwnershipTransitionRejected);
        assert(result.recovery.required);
        assert(result.recovery.applied_phase ==
               CancelRecoveryPhase::DurableOnly);
        assert(fixture.pipeline.fail_stopped());
        assert(fixture.commit_log.commit_calls == 1U);
        assert(fixture.queue.enqueue_calls == 0U);
    }
    {
        Fixture fixture;
        fixture.queue.force_enqueue_failure = true;
        const CancelPipelineResult result =
            fixture.pipeline.try_cancel(cancel_command(), metadata());
        assert(result.status == CancelPipelineStatus::QueueInvariantViolation);
        assert(result.recovery.required);
        assert(result.recovery.applied_phase ==
               CancelRecoveryPhase::OwnershipMarked);
        assert(fixture.pipeline.fail_stopped());
        assert(fixture.commit_log.commit_calls == 1U);
        assert(fixture.ownership.child.state == ActiveChildState::CancelPending);
        assert(fixture.queue.size == 0U);
    }
}

class TwoChildMassCancelSource final : public IBoundedMassCancelSource {
public:
    [[nodiscard]] MassCancelNextStatus next(
        MassCancelCursor& cursor,
        const std::uint32_t max_slots_this_step,
        ActiveChildSnapshot& child) noexcept override {
        if (max_slots_this_step == 0U) {
            return MassCancelNextStatus::BudgetReached;
        }
        if (cursor.next_slot >= children.size()) {
            return MassCancelNextStatus::Complete;
        }
        child = children[cursor.next_slot++];
        ++cursor.visited;
        ++cursor.emitted;
        return MassCancelNextStatus::Found;
    }

    std::array<ActiveChildSnapshot, 2U> children{
        working_child(), working_child()};
};

void test_mass_cancel_cursor_is_caller_bounded() {
    TwoChildMassCancelSource source;
    source.children[1U].child_id = ChildOrderId{301U};
    MassCancelCursor cursor{};
    ActiveChildSnapshot child;
    assert(source.next(cursor, 1U, child) == MassCancelNextStatus::Found);
    assert(child.child_id == kChild);
    assert(source.next(cursor, 0U, child) ==
           MassCancelNextStatus::BudgetReached);
    assert(cursor.visited == 1U);
    assert(cursor.emitted == 1U);
}

void test_cancel_then_replace_never_releases_early() {
    const ActiveChildSnapshot child = working_child();
    CancelThenReplaceGate gate;
    assert(gate.begin(child, 900U));
    assert(gate.state() == CancelThenReplaceState::AwaitingCancelDispatch);
    assert(!gate.try_release_replacement());
    assert(!gate.observe_terminal_or_reconciled(
        kChild, kOwnershipGeneration, ActiveChildState::Terminal));
    assert(!gate.note_cancel_dispatched(kChild, kOwnershipGeneration + 1U, 101U));
    assert(gate.note_cancel_dispatched(kChild, kOwnershipGeneration, 101U));
    assert(!gate.try_release_replacement());
    assert(!gate.observe_terminal_or_reconciled(
        kChild, kOwnershipGeneration, ActiveChildState::Working));
    assert(gate.observe_terminal_or_reconciled(
        kChild, kOwnershipGeneration, ActiveChildState::Terminal));
    assert(gate.state() == CancelThenReplaceState::ReplacementEligible);
    assert(gate.try_release_replacement());
    assert(!gate.try_release_replacement());

    ActiveChildSnapshot pending = working_child();
    pending.state = ActiveChildState::CancelPending;
    pending.pending_client_request_id = 400U;
    pending.pending_client_sequence = 1U;
    pending.pending_client_session_epoch = 2U;
    pending.pending_cancel_attempt_id = 101U;
    pending.last_dispatch_attempt_id = 101U;
    assert(pending.valid());
    CancelThenReplaceGate reconciled;
    assert(reconciled.begin(pending, 901U));
    assert(reconciled.state() ==
           CancelThenReplaceState::AwaitingTerminalOrReconciliation);
    assert(!reconciled.try_release_replacement());
    assert(reconciled.observe_terminal_or_reconciled(
        kChild, kOwnershipGeneration, ActiveChildState::Reconciled));
    assert(reconciled.try_release_replacement());
}

}  // namespace

int main() {
    test_success_is_atomic_allocation_free_and_uses_reserved_lane();
    test_duplicate_is_idempotent_and_retry_gets_new_recorded_attempt();
    test_forged_ownership_and_stale_attempts_fail_closed();
    test_no_queue_handoff_without_valid_receipt_or_state_transition();
    test_transition_or_enqueue_race_never_creates_unauthorized_tx();
    test_mass_cancel_cursor_is_caller_bounded();
    test_cancel_then_replace_never_releases_early();
    return 0;
}
