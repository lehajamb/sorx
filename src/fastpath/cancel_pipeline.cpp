#include "sorx/fastpath/cancel_pipeline.hpp"

#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace sorx::fastpath {
namespace {

using CancelBatchWriter = support::FixedBufferWriter<1'024U>;

[[nodiscard]] constexpr bool valid_policy(
    const DispatchPipelinePolicy policy) noexcept {
    return policy.leadership_epoch != 0U &&
           policy.configuration_generation != 0U;
}

[[nodiscard]] bool ownership_matches(
    const CancelCommand& command,
    const ActiveChildSnapshot& child) noexcept {
    return child.valid() &&
           child.account_context_id == command.account_context_id &&
           child.parent_order_id == command.parent_order_id &&
           child.child_id == command.child_id &&
           child.venue_id == command.venue_id &&
           child.ownership_generation == command.expected_ownership_generation &&
           child.venue_session_id == command.expected_venue_session_id &&
           child.venue_session_epoch == command.expected_venue_session_epoch;
}

[[nodiscard]] std::size_t encode_cancel_commit_intent(
    const CancelCommand& command,
    const ActiveChildSnapshot& child,
    const EncodedFrame& frame,
    const CancelRequestMetadata metadata,
    const DispatchPipelinePolicy policy,
    const std::span<std::byte> destination) noexcept {
    if (destination.size() < kCancelCommitIntentBytes) {
        return 0U;
    }
    support::SpanWriter writer{destination.first(kCancelCommitIntentBytes)};
    if (!writer.u32(kCommitIntentMagic) ||
        !writer.u8(kCommitIntentVersion) ||
        !writer.u8(kCancelCommitIntentKind) ||
        !writer.u8(static_cast<std::uint8_t>(command.kind)) ||
        !writer.u8(0U) ||
        !writer.u64(metadata.producer_sequence) ||
        !writer.u64(policy.leadership_epoch) ||
        !writer.u64(policy.configuration_generation) ||
        !writer.u64(command.account_context_id) ||
        !writer.u64(command.parent_order_id.value()) ||
        !writer.u64(command.child_id.value()) ||
        !writer.u32(command.venue_id.value()) ||
        !writer.u64(frame.dispatch_attempt_id) ||
        !writer.u64(command.client_request_id) ||
        !writer.u64(child.ownership_generation) ||
        !writer.u32(recorder::crc32c(frame.bytes()))) {
        return 0U;
    }
    return writer.position() == kCancelCommitIntentBytes ? kCancelCommitIntentBytes
                                                         : 0U;
}

[[nodiscard]] bool build_cancel_tca_batch(
    const CancelCommand& command,
    const ActiveChildSnapshot& child,
    const EncodedFrame& frame,
    const CancelRequestMetadata metadata,
    const DispatchPipelinePolicy policy,
    recorder::DurableBatch& batch) noexcept {
    CancelBatchWriter writer;
    if (!writer.put_u32(0x534f5243U) ||  // "SORC"
        !writer.put_u16(kCancelDispatchRecordVersion) ||
        !writer.put_u64(metadata.producer_sequence) ||
        !writer.put_u64(policy.leadership_epoch) ||
        !writer.put_u64(policy.configuration_generation) ||
        !writer.put_u64(metadata.fence_time_ns) ||
        !writer.put_u64(command.client_request_id) ||
        !writer.put_u64(command.client_sequence) ||
        !writer.put_u64(command.client_session_epoch) ||
        !writer.put_u64(command.account_context_id) ||
        !writer.put_u64(command.parent_order_id.value()) ||
        !writer.put_u64(command.child_id.value()) ||
        !writer.put_u32(command.venue_id.value()) ||
        !writer.put_u64(command.expected_ownership_generation) ||
        !writer.put_u64(command.expected_venue_session_id) ||
        !writer.put_u64(command.expected_venue_session_epoch) ||
        !writer.put_u16(command.reason_code) ||
        !writer.put_u8(static_cast<std::uint8_t>(command.kind)) ||
        !writer.put_u64(child.account_context_id) ||
        !writer.put_u64(child.parent_order_id.value()) ||
        !writer.put_u64(child.child_id.value()) ||
        !writer.put_u32(child.venue_id.value()) ||
        !writer.put_u64(child.venue_session_id) ||
        !writer.put_u64(child.venue_session_epoch) ||
        !writer.put_u64(child.ownership_generation) ||
        !writer.put_u64(child.last_dispatch_attempt_id) ||
        !writer.put_u8(static_cast<std::uint8_t>(child.state)) ||
        !writer.put_u64(child.pending_client_request_id) ||
        !writer.put_u64(child.pending_client_sequence) ||
        !writer.put_u64(child.pending_client_session_epoch) ||
        !writer.put_u64(child.pending_cancel_attempt_id) ||
        !writer.put_u8(child.wire_identity.size) ||
        !writer.put_bytes(child.wire_identity.value()) ||
        !writer.put_u32(frame.venue_id) ||
        !writer.put_u64(frame.child_id) ||
        !writer.put_u64(frame.dispatch_attempt_id) ||
        !writer.put_u64(frame.leadership_epoch) ||
        !writer.put_u64(frame.configuration_generation) ||
        !writer.put_u8(static_cast<std::uint8_t>(frame.dispatch_class)) ||
        !writer.put_u16(frame.size) ||
        !writer.put_bytes(frame.bytes()) || !writer.valid()) {
        return false;
    }
    return batch.try_append_record(
               kCancelDispatchRecordType,
               kCancelDispatchRecordVersion,
               writer.bytes()) &&
           batch.valid();
}

}  // namespace

RouteKernelActiveChildOwnership::RouteKernelActiveChildOwnership(
    dataplane::RouteKernel& kernel,
    const std::uint64_t account_context_id) noexcept
    : kernel_(&kernel), account_context_id_(account_context_id) {}

OwnershipLookupResult RouteKernelActiveChildOwnership::lookup(
    const ChildOrderId child_id) const noexcept {
    OwnershipLookupResult result;
    if (kernel_ == nullptr || account_context_id_ == 0U) {
        result.status = OwnershipLookupStatus::Unavailable;
        return result;
    }
    const dataplane::ActiveChildLookupResult found =
        kernel_->lookup_active_child(child_id);
    if (found.status == dataplane::ActiveChildLookupStatus::NotFound) {
        return result;
    }
    if (found.status != dataplane::ActiveChildLookupStatus::Found) {
        result.status = OwnershipLookupStatus::Unavailable;
        return result;
    }
    const dataplane::ActiveChildOwnershipSnapshot& source = found.snapshot;
    ActiveChildSnapshot& target = result.snapshot;
    target.account_context_id = account_context_id_;
    target.parent_order_id = source.parent_order_id;
    target.child_id = source.child_id;
    target.venue_id = source.venue_id;
    target.venue_session_id = source.venue_session_id;
    target.venue_session_epoch = source.venue_session_epoch;
    target.ownership_generation = source.ownership_generation;
    target.last_dispatch_attempt_id = source.last_dispatch_attempt_id;
    target.wire_identity = source.wire_identity;
    target.state = source.state ==
            dataplane::ActiveChildOwnershipState::CancelPending
        ? ActiveChildState::CancelPending
        : ActiveChildState::Working;
    target.pending_client_request_id = source.pending_client_request_id;
    target.pending_client_sequence = source.pending_client_sequence;
    target.pending_client_session_epoch =
        source.pending_client_session_epoch;
    target.pending_cancel_attempt_id = source.pending_cancel_attempt_id;
    if (!target.valid()) {
        result.status = OwnershipLookupStatus::Unavailable;
        return result;
    }
    result.status = OwnershipLookupStatus::Found;
    return result;
}

OwnershipTransitionStatus RouteKernelActiveChildOwnership::mark_cancel_pending(
    const CancelPendingTransition& transition) noexcept {
    if (kernel_ == nullptr || account_context_id_ == 0U ||
        transition.expected.account_context_id != account_context_id_) {
        return OwnershipTransitionStatus::Rejected;
    }
    dataplane::ActiveChildOwnershipSnapshot expected;
    expected.parent_order_id = transition.expected.parent_order_id;
    expected.child_id = transition.expected.child_id;
    expected.venue_id = transition.expected.venue_id;
    expected.venue_session_id = transition.expected.venue_session_id;
    expected.venue_session_epoch = transition.expected.venue_session_epoch;
    expected.ownership_generation = transition.expected.ownership_generation;
    expected.last_dispatch_attempt_id =
        transition.expected.last_dispatch_attempt_id;
    expected.wire_identity = transition.expected.wire_identity;
    expected.state = transition.expected.state == ActiveChildState::CancelPending
        ? dataplane::ActiveChildOwnershipState::CancelPending
        : dataplane::ActiveChildOwnershipState::Working;
    expected.pending_client_request_id =
        transition.expected.pending_client_request_id;
    expected.pending_client_sequence =
        transition.expected.pending_client_sequence;
    expected.pending_client_session_epoch =
        transition.expected.pending_client_session_epoch;
    expected.pending_cancel_attempt_id =
        transition.expected.pending_cancel_attempt_id;
    const dataplane::ActiveChildTransitionStatus changed =
        kernel_->mark_cancel_pending({
            expected,
            transition.client_request_id,
            transition.client_sequence,
            transition.client_session_epoch,
            transition.dispatch_attempt_id,
        });
    switch (changed) {
        case dataplane::ActiveChildTransitionStatus::Marked:
            return OwnershipTransitionStatus::Marked;
        case dataplane::ActiveChildTransitionStatus::StaleSnapshot:
            return OwnershipTransitionStatus::StaleSnapshot;
        case dataplane::ActiveChildTransitionStatus::AlreadyPendingSame:
            return OwnershipTransitionStatus::AlreadyPendingSame;
        case dataplane::ActiveChildTransitionStatus::AlreadyPendingOther:
            return OwnershipTransitionStatus::AlreadyPendingOther;
        case dataplane::ActiveChildTransitionStatus::Terminal:
            return OwnershipTransitionStatus::Terminal;
        case dataplane::ActiveChildTransitionStatus::Rejected:
        case dataplane::ActiveChildTransitionStatus::GenerationExhausted:
            return OwnershipTransitionStatus::Rejected;
    }
    return OwnershipTransitionStatus::Rejected;
}

AttemptAssignment BoundedDispatchAttemptSource::assign_after(
    const std::uint64_t exclusive_floor) noexcept {
    if (exclusive_floor == std::numeric_limits<std::uint64_t>::max()) {
        return {AttemptAssignmentStatus::InvalidFloor, 0U};
    }
    if (exhausted_ || next_attempt_id_ == 0U ||
        next_attempt_id_ > maximum_attempt_id_) {
        exhausted_ = true;
        return {AttemptAssignmentStatus::Exhausted, 0U};
    }
    if (next_attempt_id_ <= exclusive_floor) {
        return {AttemptAssignmentStatus::InvalidFloor, 0U};
    }

    const std::uint64_t assigned = next_attempt_id_;
    if (assigned == maximum_attempt_id_) {
        exhausted_ = true;
    } else {
        ++next_attempt_id_;
    }
    return {AttemptAssignmentStatus::Assigned, assigned};
}

bool FixedCancelVenueRegistry::bind(const CancelVenueBinding& binding) noexcept {
    if (sealed_ || !static_cast<bool>(binding.venue_id) ||
        binding.cancel_queue == nullptr || binding.encoder == nullptr ||
        size_ == bindings_.size() || find(binding.venue_id) != nullptr) {
        return false;
    }
    bindings_[size_++] = binding;
    return true;
}

const CancelVenueBinding* FixedCancelVenueRegistry::find(
    const VenueId venue_id) const noexcept {
    for (std::size_t index{}; index < size_; ++index) {
        if (bindings_[index].venue_id == venue_id) {
            return &bindings_[index];
        }
    }
    return nullptr;
}

CancelPipeline::CancelPipeline(
    recorder::ICommitLog& commit_log,
    IActiveChildOwnership& ownership,
    BoundedDispatchAttemptSource& attempts,
    const FixedCancelVenueRegistry& venues,
    const DispatchPipelinePolicy policy) noexcept
    : commit_log_(&commit_log),
      ownership_(&ownership),
      attempts_(&attempts),
      venues_(&venues),
      policy_(policy) {}

bool CancelPipeline::fail_stopped() const noexcept {
    return recovery_.required;
}

CancelRecoveryRequirement CancelPipeline::recovery_requirement()
    const noexcept {
    return recovery_;
}

void CancelPipeline::require_recovery(
    const CancelCommand& command,
    const std::uint64_t producer_sequence,
    const recorder::CommitReceipt* const receipt,
    const std::uint64_t dispatch_attempt_id,
    const CancelRecoveryPhase applied_phase) noexcept {
    recovery_.required = true;
    recovery_.producer_sequence = producer_sequence;
    recovery_.child_id = command.child_id.value();
    recovery_.dispatch_attempt_id = dispatch_attempt_id;
    recovery_.applied_phase = applied_phase;
    if (receipt != nullptr) {
        recovery_.commit_seq = receipt->commit_seq;
        recovery_.record_hash = receipt->record_hash;
    }
}

CancelPipelineResult CancelPipeline::try_cancel(
    const CancelCommand& command,
    const CancelRequestMetadata& metadata) noexcept {
    CancelPipelineResult result;
    if (recovery_.required) {
        result.status = CancelPipelineStatus::FailStopped;
        result.recovery = recovery_;
        return result;
    }
    if (!command.valid() || !metadata.valid() || commit_log_ == nullptr ||
        ownership_ == nullptr || attempts_ == nullptr || venues_ == nullptr) {
        result.status = CancelPipelineStatus::InvalidCommand;
        return result;
    }
    if (!valid_policy(policy_)) {
        result.status = CancelPipelineStatus::PolicyInvalid;
        return result;
    }
    if (!venues_->sealed()) {
        result.status = CancelPipelineStatus::VenueUnavailable;
        return result;
    }

    const CancelVenueBinding* const venue = venues_->find(command.venue_id);
    if (venue == nullptr || venue->cancel_queue == nullptr || venue->encoder == nullptr) {
        result.status = CancelPipelineStatus::VenueUnavailable;
        return result;
    }

    const OwnershipLookupResult lookup = ownership_->lookup(command.child_id);
    if (lookup.status == OwnershipLookupStatus::NotFound) {
        result.status = CancelPipelineStatus::OwnershipNotFound;
        return result;
    }
    if (lookup.status != OwnershipLookupStatus::Found) {
        result.status = CancelPipelineStatus::OwnershipUnavailable;
        return result;
    }
    const ActiveChildSnapshot& child = lookup.snapshot;
    if (!ownership_matches(command, child)) {
        result.status = CancelPipelineStatus::OwnershipMismatch;
        return result;
    }
    if (child.state == ActiveChildState::Terminal ||
        child.state == ActiveChildState::Reconciled) {
        result.status = CancelPipelineStatus::AlreadyTerminal;
        return result;
    }
    if (child.same_cancel_identity(command)) {
        result.status = CancelPipelineStatus::DuplicateAlreadyPending;
        result.dispatch_attempt_id = child.pending_cancel_attempt_id;
        return result;
    }
    if (command.kind == CancelRequestKind::Cancel &&
        child.state == ActiveChildState::CancelPending) {
        result.status = CancelPipelineStatus::CancelAlreadyPending;
        return result;
    }
    if (command.kind == CancelRequestKind::Retry &&
        child.state != ActiveChildState::CancelPending) {
        result.status = CancelPipelineStatus::RetryNotPending;
        return result;
    }
    if (command.kind == CancelRequestKind::Retry &&
        child.pending_client_session_epoch != command.client_session_epoch) {
        result.status = CancelPipelineStatus::OwnershipMismatch;
        return result;
    }
    if (venue->cancel_queue->cancel_available_approx() == 0U) {
        result.status = CancelPipelineStatus::CancelQueueFull;
        return result;
    }

    const AttemptAssignment attempt = attempts_->assign_after(
        child.last_dispatch_attempt_id);
    if (attempt.status != AttemptAssignmentStatus::Assigned) {
        result.status = CancelPipelineStatus::AttemptUnavailable;
        return result;
    }
    result.dispatch_attempt_id = attempt.attempt_id;

    EncodedFrame frame;
    const FrameEncodeResult encoded = venue->encoder->encode_cancel(
        command, child, attempt.attempt_id, frame.storage);
    if (!encoded.encoded() || encoded.size > frame.storage.size()) {
        result.status = CancelPipelineStatus::EncodeRejected;
        return result;
    }
    frame.venue_id = command.venue_id.value();
    frame.child_id = command.child_id.value();
    frame.dispatch_attempt_id = attempt.attempt_id;
    frame.leadership_epoch = policy_.leadership_epoch;
    frame.configuration_generation = policy_.configuration_generation;
    frame.venue_session_id = child.venue_session_id;
    frame.venue_session_epoch = child.venue_session_epoch;
    frame.ownership_generation = child.ownership_generation;
    frame.dispatch_class = DispatchClass::CancelOrReconcile;
    frame.size = encoded.size;
    if (!frame.valid()) {
        result.status = CancelPipelineStatus::EncodeRejected;
        return result;
    }

    recorder::DurableBatch tca_batch{
        recorder::DurabilityLane::Cancel, metadata.producer_sequence};
    const bool capture_tca = commit_log_->captures_tca_batches();
    if (capture_tca) {
        tca_batch.set_leadership_epoch(policy_.leadership_epoch);
        tca_batch.set_configuration_generation(policy_.configuration_generation);
        if (!tca_batch.set_dispatch_authorization(
                recorder::DispatchAuthorization{
                    command.child_id.value(), attempt.attempt_id, 1U}) ||
            !build_cancel_tca_batch(
                command, child, frame, metadata, policy_, tca_batch)) {
            result.status = CancelPipelineStatus::CommitRejected;
            return result;
        }
    }

    std::array<std::byte, kCancelCommitIntentBytes> intent_storage{};
    const std::size_t intent_size = encode_cancel_commit_intent(
        command, child, frame, metadata, policy_, intent_storage);
    if (intent_size != kCancelCommitIntentBytes) {
        result.status = CancelPipelineStatus::CommitRejected;
        return result;
    }
    result.committed_intent_bytes = static_cast<std::uint16_t>(intent_size);
    const std::span<const std::byte> intent_bytes{
        intent_storage.data(), intent_size};

    result.commit_status = commit_log_->try_commit_sync(
        recorder::DurabilityLane::Cancel,
        metadata.producer_sequence,
        policy_.leadership_epoch,
        policy_.configuration_generation,
        intent_bytes,
        result.receipt);
    if (result.commit_status != recorder::CommitStatus::Committed) {
        result.status = CancelPipelineStatus::CommitRejected;
        return result;
    }
    if (!static_cast<bool>(result.receipt) ||
        result.receipt.commit_seq > commit_log_->durable_high_water() ||
        result.receipt.producer_sequence != metadata.producer_sequence ||
        result.receipt.leadership_epoch != policy_.leadership_epoch ||
        result.receipt.configuration_generation != policy_.configuration_generation ||
        result.receipt.lane != recorder::DurabilityLane::Cancel ||
        !recorder::verify_commit_receipt(result.receipt, intent_bytes)) {
        result.status = CancelPipelineStatus::CommitReceiptInvalid;
        require_recovery(
            command,
            metadata.producer_sequence,
            &result.receipt,
            attempt.attempt_id,
            CancelRecoveryPhase::DurableOnly);
        result.recovery = recovery_;
        return result;
    }
    if (capture_tca) {
        commit_log_->export_tca_batch(result.receipt, tca_batch);
    }

    const CancelPendingTransition transition{
        child,
        command.client_request_id,
        command.client_sequence,
        command.client_session_epoch,
        attempt.attempt_id,
        result.receipt.commit_seq,
        policy_.leadership_epoch,
        policy_.configuration_generation,
    };
    const OwnershipTransitionStatus changed =
        ownership_->mark_cancel_pending(transition);
    if (changed == OwnershipTransitionStatus::AlreadyPendingSame) {
        result.status = CancelPipelineStatus::DuplicateAlreadyPending;
        require_recovery(
            command,
            metadata.producer_sequence,
            &result.receipt,
            attempt.attempt_id,
            CancelRecoveryPhase::DurableOnly);
        result.recovery = recovery_;
        return result;
    }
    if (changed != OwnershipTransitionStatus::Marked) {
        result.status = CancelPipelineStatus::OwnershipTransitionRejected;
        require_recovery(
            command,
            metadata.producer_sequence,
            &result.receipt,
            attempt.attempt_id,
            CancelRecoveryPhase::DurableOnly);
        result.recovery = recovery_;
        return result;
    }
    if (!venue->cancel_queue->try_enqueue_cancel(
            frame, result.receipt.commit_seq)) {
        result.status = CancelPipelineStatus::QueueInvariantViolation;
        require_recovery(
            command,
            metadata.producer_sequence,
            &result.receipt,
            attempt.attempt_id,
            CancelRecoveryPhase::OwnershipMarked);
        result.recovery = recovery_;
        return result;
    }

    result.status = CancelPipelineStatus::Enqueued;
    return result;
}

bool CancelThenReplaceGate::begin(
    const ActiveChildSnapshot& child,
    const std::uint64_t replacement_request_id) noexcept {
    if (state_ != CancelThenReplaceState::Idle || !child.valid() ||
        replacement_request_id == 0U ||
        (child.state != ActiveChildState::Working &&
         child.state != ActiveChildState::CancelPending)) {
        return false;
    }
    child_id_ = child.child_id;
    ownership_generation_ = child.ownership_generation;
    replacement_request_id_ = replacement_request_id;
    if (child.state == ActiveChildState::CancelPending) {
        cancel_attempt_id_ = child.pending_cancel_attempt_id;
        state_ = CancelThenReplaceState::AwaitingTerminalOrReconciliation;
    } else {
        state_ = CancelThenReplaceState::AwaitingCancelDispatch;
    }
    return true;
}

bool CancelThenReplaceGate::note_cancel_dispatched(
    const ChildOrderId child_id,
    const std::uint64_t ownership_generation,
    const std::uint64_t cancel_attempt_id) noexcept {
    if (state_ != CancelThenReplaceState::AwaitingCancelDispatch ||
        child_id != child_id_ || ownership_generation != ownership_generation_ ||
        cancel_attempt_id == 0U) {
        return false;
    }
    cancel_attempt_id_ = cancel_attempt_id;
    state_ = CancelThenReplaceState::AwaitingTerminalOrReconciliation;
    return true;
}

bool CancelThenReplaceGate::observe_terminal_or_reconciled(
    const ChildOrderId child_id,
    const std::uint64_t ownership_generation,
    const ActiveChildState observed_state) noexcept {
    if (state_ != CancelThenReplaceState::AwaitingTerminalOrReconciliation ||
        child_id != child_id_ || ownership_generation != ownership_generation_ ||
        (observed_state != ActiveChildState::Terminal &&
         observed_state != ActiveChildState::Reconciled)) {
        return false;
    }
    state_ = CancelThenReplaceState::ReplacementEligible;
    return true;
}

bool CancelThenReplaceGate::try_release_replacement() noexcept {
    if (state_ != CancelThenReplaceState::ReplacementEligible) {
        return false;
    }
    state_ = CancelThenReplaceState::ReplacementReleased;
    return true;
}

void CancelThenReplaceGate::abort() noexcept {
    if (state_ != CancelThenReplaceState::ReplacementReleased) {
        state_ = CancelThenReplaceState::Aborted;
    }
}

}  // namespace sorx::fastpath
