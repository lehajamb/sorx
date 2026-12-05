#include "sorx/fastpath/dispatch_pipeline.hpp"

#include "sorx/support/endian_io.hpp"
#include "sorx/support/crc32c.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <optional>

namespace sorx::fastpath {
namespace {

using BatchWriter =
    support::FixedBufferWriter<recorder::kMaximumDurableBatchBytes>;

[[nodiscard]] bool append_record(
    recorder::DurableBatch& batch,
    const DispatchRecordType type,
    const BatchWriter& writer) noexcept {
    return writer.valid() && batch.try_append_record(
        static_cast<std::uint16_t>(type),
        kDispatchRecordVersion,
        writer.bytes());
}

[[nodiscard]] bool write_book_version(
    BatchWriter& writer,
    const md::BookVersion& version) noexcept {
    return writer.put_u32(version.venue.value()) &&
        writer.put_u32(version.instrument.value()) &&
        writer.put_u64(version.feed_session_epoch) &&
        writer.put_u64(version.recovery_generation) &&
        writer.put_u64(version.view_generation) &&
        writer.put_u64(version.last_applied_sequence) &&
        writer.put_u64(version.next_sequence);
}

[[nodiscard]] bool write_policy_versions(
    BatchWriter& writer,
    const policy::PolicyVersionPin& pin) noexcept {
    return writer.put_u64(pin.policy_generation) &&
        writer.put_u64(pin.fee_generation) &&
        writer.put_u64(pin.metric_generation) &&
        writer.put_u64(pin.weight_generation) &&
        writer.put_u64(pin.compliance_generation) &&
        writer.put_u64(pin.compliance_rule_pack_id) &&
        writer.put_u64(pin.compliance_rule_pack_version) &&
        writer.put_u64(pin.compliance_effective_from_utc_ns) &&
        writer.put_u64(pin.compliance_effective_until_utc_ns);
}

[[nodiscard]] bool write_policy_order(
    BatchWriter& writer,
    const policy::PolicyOrder& order) noexcept {
    return writer.put_u64(order.parent_order_id.value()) &&
        writer.put_u32(order.instrument.value()) &&
        writer.put_u8(static_cast<std::uint8_t>(order.side)) &&
        writer.put_u8(static_cast<std::uint8_t>(order.intent)) &&
        writer.put_u64(order.quantity.units) &&
        writer.put_i64(order.limit_price.units) &&
        writer.put_u64(order.decision_monotonic_ns) &&
        writer.put_u64(order.decision_utc_ns);
}

[[nodiscard]] bool write_fact_versions(
    BatchWriter& writer,
    const policy::VenueFactPin& pin) noexcept {
    return writer.put_u32(pin.venue.value()) &&
        writer.put_u64(pin.versions.route_generation) &&
        writer.put_u64(pin.versions.market_generation) &&
        writer.put_u64(pin.versions.order_entry_generation) &&
        writer.put_u64(pin.versions.risk_generation) &&
        writer.put_u64(pin.versions.throttle_generation) &&
        writer.put_u64(pin.versions.tx_credit_generation) &&
        writer.put_u64(pin.versions.protected_quote_generation) &&
        writer.put_u64(pin.versions.fee_generation) &&
        writer.put_u64(pin.versions.metric_generation);
}

[[nodiscard]] bool write_score(
    BatchWriter& writer,
    const policy::ScoreBreakdown& score) noexcept {
    return writer.put_i64(score.depth_reward) &&
        writer.put_i64(score.fee_economics) &&
        writer.put_i64(score.fill_quality_reward) &&
        writer.put_i64(score.adverse_selection_penalty) &&
        writer.put_i64(score.latency_penalty) &&
        writer.put_i64(score.reject_penalty) &&
        writer.put_i64(score.total) && writer.put_bool(score.saturated);
}

[[nodiscard]] bool write_adaptive_policy_overlay(
    BatchWriter& writer,
    const dataplane::AdaptivePolicyOverlay& overlay) noexcept {
    if (!writer.put_bool(overlay.applied)) {
        return false;
    }
    if (!overlay.applied) {
        return true;
    }
    if (!writer.put_bool(overlay.eligible) || !writer.put_u16(overlay.rank) ||
        !writer.put_u8(static_cast<std::uint8_t>(overlay.exclusion_reason)) ||
        !write_policy_versions(writer, overlay.versions) ||
        !write_policy_order(writer, overlay.order) ||
        !write_fact_versions(writer, overlay.fact_pin)) {
        return false;
    }
    if (!overlay.eligible) {
        return true;
    }
    const policy::RankedCandidate& evidence = overlay.evidence;
    return writer.put_u32(evidence.venue.value()) &&
        writer.put_i64(evidence.executable_price.units) &&
        writer.put_u64(evidence.available_depth.units) &&
        writer.put_u64(evidence.quote_age_ns) &&
        writer.put_u64(evidence.maximum_quote_age_ns) &&
        writer.put_u32(evidence.throttle_credits) &&
        writer.put_u32(evidence.normal_tx_credits) &&
        writer.put_bool(evidence.protected_quote.view_healthy) &&
        writer.put_bool(evidence.protected_quote.best_opposite_present) &&
        writer.put_i64(evidence.protected_quote.best_opposite_price.units) &&
        writer.put_u32(static_cast<std::uint32_t>(evidence.fee_ppm_used)) &&
        writer.put_u32(evidence.metrics.fill_quality_ppm) &&
        writer.put_u32(evidence.metrics.adverse_selection_ppm) &&
        writer.put_u32(evidence.metrics.reject_rate_ppm) &&
        writer.put_u64(evidence.metrics.measured_latency_ns) &&
        write_score(writer, evidence.score) &&
        writer.put_u32(evidence.configured_priority);
}

[[nodiscard]] constexpr RemainderAccountingStatus remainder_status(
    const risk::RiskAccountingStatus status) noexcept {
    switch (status) {
        case risk::RiskAccountingStatus::Applied:
            return RemainderAccountingStatus::Applied;
        case risk::RiskAccountingStatus::ParentNotFound:
            return RemainderAccountingStatus::ParentNotFound;
        case risk::RiskAccountingStatus::InvalidQuantity:
            return RemainderAccountingStatus::InvalidQuantity;
        case risk::RiskAccountingStatus::QuantityExceedsReservation:
            return RemainderAccountingStatus::QuantityExceedsReservation;
        case risk::RiskAccountingStatus::InvariantViolation:
            return RemainderAccountingStatus::InvariantViolation;
        case risk::RiskAccountingStatus::GenerationExhausted:
            return RemainderAccountingStatus::GenerationExhausted;
        case risk::RiskAccountingStatus::RecoveryOnly:
            return RemainderAccountingStatus::RecoveryOnly;
    }
    return RemainderAccountingStatus::InvariantViolation;
}

[[nodiscard]] const dataplane::BookSlotView* find_view(
    const std::span<const dataplane::BookSlotView> views,
    const VenueId venue) noexcept {
    for (const dataplane::BookSlotView& view : views) {
        if (view.venue == venue) {
            return &view;
        }
    }
    return nullptr;
}

[[nodiscard]] bool write_view_metadata(
    BatchWriter& writer,
    const dataplane::BookSlotView* const view) noexcept {
    if (!writer.put_bool(view != nullptr)) {
        return false;
    }
    if (view == nullptr) {
        return true;
    }
    if (!writer.put_u32(view->venue.value()) ||
        !writer.put_u32(view->instrument.value()) ||
        !writer.put_u64(view->adjacency_generation) ||
        !writer.put_u8(static_cast<std::uint8_t>(view->market_data_state)) ||
        !writer.put_u8(static_cast<std::uint8_t>(view->order_entry_state)) ||
        !writer.put_u8(static_cast<std::uint8_t>(view->egress_state)) ||
        !writer.put_u8(static_cast<std::uint8_t>(view->instrument_state)) ||
        !writer.put_u64(view->feed_epoch) ||
        !writer.put_u64(view->source_health_generation) ||
        !writer.put_u64(view->monotonic_receive_time_ns) ||
        !writer.put_u64(view->monotonic_publication_time_ns) ||
        !writer.put_u64(view->maximum_quote_age_ns) ||
        !writer.put_u64(view->tx_credit_generation) ||
        !writer.put_u64(view->throttle_generation) ||
        !writer.put_u32(view->normal_tx_credits) ||
        !writer.put_u32(view->cancel_reserved_tx_credits) ||
        !writer.put_u32(view->throttle_credits) ||
        !writer.put_bool(view->has_book) ||
        !writer.put_bool(view->source_healthy) ||
        !writer.put_bool(view->conversion_compatible) ||
        !writer.put_bool(view->risk_allowed)) {
        return false;
    }
    if (!view->has_book) {
        return true;
    }
    return write_book_version(writer, view->book.version()) &&
        writer.put_u32(view->book.channel.value()) &&
        writer.put_u32(view->book.profile.value()) &&
        writer.put_i64(view->book.exchange_timestamp_ns) &&
        writer.put_u64(view->book.local_receive_time_ns) &&
        writer.put_u64(view->book.local_publication_time_ns) &&
        writer.put_u8(static_cast<std::uint8_t>(view->book.feed_state)) &&
        writer.put_u8(static_cast<std::uint8_t>(view->book.trading_state)) &&
        writer.put_bool(view->book.depth_truncated);
}

[[nodiscard]] bool write_depth_slice(
    BatchWriter& writer,
    const VenueId venue,
    const Side side,
    const std::uint16_t index,
    const md::Level& level) noexcept {
    return writer.put_u32(venue.value()) &&
        writer.put_u8(static_cast<std::uint8_t>(side)) &&
        writer.put_u16(index) && writer.put_i64(level.price.units) &&
        writer.put_u64(level.quantity.units) &&
        writer.put_u32(level.order_count);
}

[[nodiscard]] bool write_risk_command(
    BatchWriter& writer,
    const risk::RiskCommand& command) noexcept {
    return writer.put_u8(static_cast<std::uint8_t>(command.kind)) &&
        writer.put_u64(command.request_id) &&
        writer.put_bytes(command.payload_digest) &&
        writer.put_u64(command.client_id) &&
        writer.put_u64(command.account_id) &&
        writer.put_u64(command.parent_order_id.value()) &&
        writer.put_u32(command.instrument.value()) &&
        writer.put_u8(static_cast<std::uint8_t>(command.side)) &&
        writer.put_u64(command.quantity.units) &&
        writer.put_i64(command.limit_price.units);
}

[[nodiscard]] bool write_scope_counters(
    BatchWriter& writer,
    const risk::ScopeRiskCounters& counters) noexcept {
    return writer.put_bool(counters.found) &&
        writer.put_u64(counters.open_quantity.units) &&
        writer.put_u64(counters.open_notional.units) &&
        writer.put_u32(counters.open_orders) &&
        writer.put_u32(counters.normal_tokens) &&
        writer.put_u32(counters.cancel_tokens);
}

[[nodiscard]] constexpr bool valid_policy(
    const DispatchPipelinePolicy policy) noexcept {
    return policy.leadership_epoch != 0U &&
           policy.configuration_generation != 0U;
}

[[nodiscard]] bool command_matches_parent(
    const risk::RiskCommand& command,
    const ParentOrder& parent) noexcept {
    return command.kind == risk::RiskCommandKind::NewOrder &&
        command.parent_order_id == parent.id &&
        command.instrument == parent.instrument && command.side == parent.side &&
        command.quantity == parent.quantity &&
        command.limit_price == parent.limit_price;
}

}  // namespace

std::uint32_t dispatch_child_binding_crc(std::span<const std::byte> frame,
                                        std::span<const std::byte> cancel_wire) noexcept {
    support::Crc32c checksum;
    checksum.update(frame);
    checksum.update(cancel_wire);
    const auto length = static_cast<std::byte>(cancel_wire.size());
    checksum.update({&length, 1});
    return checksum.finish();
}

std::size_t encode_dispatch_commit_intent(
    const DispatchCommitIntent& intent,
    const std::span<std::byte> destination) noexcept {
    if (intent.child_count == 0U ||
        intent.child_count > intent.children.size() ||
        intent.producer_sequence == 0U || intent.leadership_epoch == 0U ||
        intent.configuration_generation == 0U ||
        intent.parent_order_id == 0U || intent.account_id == 0U ||
        intent.client_id == 0U || intent.instrument_id == 0U ||
        intent.parent_quantity_units == 0U ||
        intent.limit_price_units <= 0 || intent.first_child_id == 0U ||
        intent.first_attempt_id == 0U) {
        return 0U;
    }
    const std::size_t required = kDispatchCommitIntentHeaderBytes +
        static_cast<std::size_t>(intent.child_count) *
            kDispatchCommitIntentChildBytes;
    if (destination.size() < required) {
        return 0U;
    }
    const std::uint8_t flags = static_cast<std::uint8_t>(
        (static_cast<std::uint8_t>(intent.side) & 0x01U) |
        ((static_cast<std::uint8_t>(intent.routing_intent) & 0x07U) << 1U));
    support::SpanWriter writer{destination.first(required)};
    if (!writer.u32(kCommitIntentMagic) ||
        !writer.u8(kCommitIntentVersion) ||
        !writer.u8(kDispatchCommitIntentKind) ||
        !writer.u8(flags) ||
        !writer.u8(intent.child_count) ||
        !writer.u64(intent.producer_sequence) ||
        !writer.u64(intent.leadership_epoch) ||
        !writer.u64(intent.configuration_generation) ||
        !writer.u64(intent.parent_order_id) ||
        !writer.u64(intent.account_id) ||
        !writer.u64(intent.client_id) ||
        !writer.u32(intent.instrument_id) ||
        !writer.u64(intent.parent_quantity_units) ||
        !writer.i64(intent.limit_price_units) ||
        !writer.u64(intent.first_child_id) ||
        !writer.u64(intent.first_attempt_id)) {
        return 0U;
    }
    for (std::size_t index = 0U; index < intent.child_count; ++index) {
        const DispatchCommitIntentChild& child = intent.children[index];
        if (child.venue_id == 0U || child.quantity_units == 0U ||
            !writer.u32(child.venue_id) ||
            !writer.u64(child.quantity_units) ||
            !writer.u32(child.binding_crc32c)) {
            return 0U;
        }
    }
    return writer.position() == required ? required : 0U;
}

bool VenueTxQueues::try_enqueue_normal(
    const EncodedFrame& frame,
    const recorder::CommitSeq commit_seq) noexcept {
    return frame.valid() && commit_seq != recorder::kInvalidCommitSeq &&
           frame.dispatch_class == DispatchClass::NewOrReplace &&
           normal_.try_push(AuthorizedFrame{
               frame, commit_seq, recorder::DurabilityLane::Normal});
}

bool VenueTxQueues::try_enqueue_cancel(
    const EncodedFrame& frame,
    const recorder::CommitSeq commit_seq) noexcept {
    return frame.valid() && commit_seq != recorder::kInvalidCommitSeq &&
           frame.dispatch_class == DispatchClass::CancelOrReconcile &&
           cancel_.try_push(AuthorizedFrame{
               frame, commit_seq, recorder::DurabilityLane::Cancel});
}

bool VenueTxQueues::try_pop_normal(AuthorizedFrame& output) noexcept {
    return normal_.try_pop(output);
}

bool VenueTxQueues::try_pop_cancel(AuthorizedFrame& output) noexcept {
    return cancel_.try_pop(output);
}

std::size_t VenueTxQueues::normal_size_approx() const noexcept {
    return normal_.size_approx();
}

std::size_t VenueTxQueues::cancel_size_approx() const noexcept {
    return cancel_.size_approx();
}

std::size_t VenueTxQueues::normal_available_approx() const noexcept {
    return kNormalVenueQueueCapacity - normal_.size_approx();
}

std::size_t VenueTxQueues::cancel_available_approx() const noexcept {
    return kCancelVenueQueueCapacity - cancel_.size_approx();
}

VenueRegistrationStatus FixedVenueRegistry::register_venue(
    const VenueId venue,
    VenueTxQueues& queues,
    IChildFrameEncoder& encoder) noexcept {
    if (sealed_) {
        return VenueRegistrationStatus::RegistrySealed;
    }
    if (!venue) {
        return VenueRegistrationStatus::InvalidBinding;
    }
    if (find(venue)) {
        return VenueRegistrationStatus::DuplicateVenue;
    }
    if (count_ == bindings_.size()) {
        return VenueRegistrationStatus::CapacityExceeded;
    }
    bindings_[count_++] = VenueDispatchBinding{venue, &queues, &encoder};
    return VenueRegistrationStatus::Registered;
}

bool FixedVenueRegistry::seal() noexcept {
    if (sealed_ || count_ == 0U) {
        return false;
    }
    sealed_ = true;
    return true;
}

VenueLookup FixedVenueRegistry::find(const VenueId venue) const noexcept {
    for (std::uint16_t index{}; index < count_; ++index) {
        if (bindings_[index].venue == venue) {
            return VenueLookup{&bindings_[index], index};
        }
    }
    return {};
}

bool FixedVenueRegistry::sealed() const noexcept {
    return sealed_;
}

std::size_t FixedVenueRegistry::size() const noexcept {
    return count_;
}

DispatchPipeline::DispatchPipeline(
    dataplane::RouteKernel& route_kernel,
    recorder::ICommitLog& commit_log,
    const FixedVenueRegistry& venues,
    const DispatchPipelinePolicy policy) noexcept
    : route_kernel_(&route_kernel),
      commit_log_(&commit_log),
      venues_(&venues),
      policy_(policy) {}

bool DispatchPipeline::fail_stopped() const noexcept {
    return recovery_.required;
}

DispatchRecoveryRequirement
DispatchPipeline::recovery_requirement() const noexcept {
    return recovery_;
}

void DispatchPipeline::require_recovery(
    const recorder::CommitReceipt& receipt,
    const std::uint64_t fallback_producer_sequence,
    const RecoveryCommitPhase applied_phase,
    const risk::RiskCommitStatus risk_status,
    const dataplane::CommitStatus route_status,
    const Quantity unrouted_remainder,
    const RemainderAccountingStatus remainder_accounting_status) noexcept {
    recovery_.required = true;
    recovery_.durable_locator_complete =
        receipt.commit_seq != recorder::kInvalidCommitSeq &&
        std::any_of(
            receipt.record_hash.begin(),
            receipt.record_hash.end(),
            [](const std::byte value) noexcept { return value != std::byte{}; });
    recovery_.commit_seq = receipt.commit_seq;
    recovery_.producer_sequence = receipt.producer_sequence != 0U
        ? receipt.producer_sequence
        : fallback_producer_sequence;
    recovery_.applied_phase = applied_phase;
    recovery_.risk_commit_status = risk_status;
    recovery_.route_commit_status = route_status;
    recovery_.unrouted_remainder = unrouted_remainder;
    recovery_.remainder_accounting_status = remainder_accounting_status;
    recovery_.record_hash = receipt.record_hash;
}

DispatchPipelineResult DispatchPipeline::try_dispatch(
    const risk::RiskCommand& command,
    const ParentOrder& parent,
    const std::span<const dataplane::BookSlotView> pinned_views,
    const DispatchRequestMetadata metadata) noexcept {
    DispatchPipelineResult result;
    if (recovery_.required) {
        result.status = DispatchPipelineStatus::FailStopped;
        result.recovery = recovery_;
        return result;
    }
    if (route_kernel_ == nullptr || route_kernel_->account_risk() == nullptr ||
        commit_log_ == nullptr || venues_ == nullptr || !valid_policy(policy_) ||
        !command_matches_parent(command, parent) ||
        metadata.producer_sequence == 0U || metadata.decision_time_ns == 0U ||
        metadata.commit_time_ns < metadata.decision_time_ns ||
        metadata.fence_time_ns == 0U) {
        return result;
    }
    if (!venues_->sealed()) {
        result.status = DispatchPipelineStatus::RegistryNotReady;
        return result;
    }

    const risk::RiskPlanResult risk_plan =
        route_kernel_->account_risk()->plan(command, metadata.decision_time_ns);
    result.risk_disposition = risk_plan.disposition;
    result.risk_verdict = risk_plan.verdict;
    if (risk_plan.disposition == risk::RiskPlanDisposition::DuplicateReplay) {
        result.status = DispatchPipelineStatus::RiskDuplicateReplay;
        return result;
    }
    if (risk_plan.disposition == risk::RiskPlanDisposition::DuplicateConflict) {
        result.status = DispatchPipelineStatus::RiskDuplicateConflict;
        return result;
    }
    if (risk_plan.disposition != risk::RiskPlanDisposition::Planned ||
        risk_plan.verdict != risk::RiskVerdict::Allowed ||
        !risk_plan.delta.committable()) {
        result.status = DispatchPipelineStatus::RiskRejected;
        return result;
    }
    if (risk_plan.delta.configuration_generation !=
        policy_.configuration_generation) {
        result.status = DispatchPipelineStatus::GenerationMismatch;
        return result;
    }

    const dataplane::PlanResult route_plan = route_kernel_->plan(
        parent, pinned_views, metadata.decision_time_ns);
    result.route_plan_status = route_plan.status;
    if (!route_plan.accepted()) {
        result.status = DispatchPipelineStatus::RouteRejected;
        return result;
    }
    if (risk_plan.delta.risk_generation != route_plan.plan.risk_generation) {
        result.status = DispatchPipelineStatus::GenerationMismatch;
        return result;
    }
    const dataplane::RoutePlan& plan = route_plan.plan;
    if (plan.allocation_count == 0U ||
        plan.allocation_count > dataplane::kMaximumCandidatesPerInstrument) {
        result.status = DispatchPipelineStatus::RouteRejected;
        return result;
    }
    const auto planned_total = checked_add(plan.allocated, plan.remainder);
    if (!planned_total || *planned_total != risk_plan.delta.reservation_quantity ||
        *planned_total != parent.quantity) {
        result.status = DispatchPipelineStatus::RouteRejected;
        return result;
    }
    result.unrouted_remainder = plan.remainder;
    if (plan.remainder) {
        result.remainder_accounting_status =
            RemainderAccountingStatus::Pending;
        constexpr std::uint64_t kMaximumStateGeneration =
            std::numeric_limits<std::uint64_t>::max();
        if (risk_plan.delta.kernel_state_generation >
            kMaximumStateGeneration - 2U) {
            result.status =
                DispatchPipelineStatus::RemainderAccountingPreflightRejected;
            result.remainder_accounting_status =
                RemainderAccountingStatus::GenerationExhausted;
            return result;
        }
    }

    std::array<const VenueDispatchBinding*,
               dataplane::kMaximumCandidatesPerInstrument>
        bindings{};
    std::array<std::uint16_t, kMaximumDispatchVenues> required{};
    std::array<VenueTxQueues*, kMaximumDispatchVenues> queues_by_registry{};
    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        const VenueLookup lookup = venues_->find(plan.allocations[index].venue);
        if (!lookup || lookup.binding->queues == nullptr ||
            lookup.binding->encoder == nullptr) {
            result.status = DispatchPipelineStatus::VenueUnavailable;
            return result;
        }
        bindings[index] = lookup.binding;
        queues_by_registry[lookup.index] = lookup.binding->queues;
        if (required[lookup.index] ==
            std::numeric_limits<std::uint16_t>::max()) {
            result.status =
                DispatchPipelineStatus::NormalQueueCapacityUnavailable;
            return result;
        }
        ++required[lookup.index];
    }
    for (std::size_t index = 0U; index < venues_->size(); ++index) {
        if (required[index] != 0U &&
            (queues_by_registry[index] == nullptr ||
             queues_by_registry[index]->normal_available_approx() <
                 required[index])) {
            result.status =
                DispatchPipelineStatus::NormalQueueCapacityUnavailable;
            return result;
        }
    }

    std::array<EncodedFrame, dataplane::kMaximumCandidatesPerInstrument> frames{};
    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        EncodedFrame& frame = frames[index];
        const FrameEncodeResult encoded = bindings[index]->encoder->encode_new(
            plan.parent,
            plan.allocations[index],
            plan.planned_children[index],
            frame.storage);
        result.encode_status = encoded.status;
        if (!encoded.encoded() || encoded.size > frame.storage.size()) {
            result.status = DispatchPipelineStatus::FrameEncodingFailed;
            return result;
        }
        frame.venue_id = plan.allocations[index].venue.value();
        frame.child_id = plan.planned_children[index].child_order_id.value();
        frame.dispatch_attempt_id =
            plan.planned_children[index].dispatch_attempt_id;
        frame.leadership_epoch = policy_.leadership_epoch;
        frame.configuration_generation = policy_.configuration_generation;
        frame.venue_session_id =
            plan.planned_children[index].venue_session_id;
        frame.venue_session_epoch =
            plan.planned_children[index].venue_session_epoch;
        frame.ownership_generation =
            plan.planned_children[index].ownership_generation;
        frame.dispatch_class = DispatchClass::NewOrReplace;
        frame.size = encoded.size;
        if (!frame.valid()) {
            result.status = DispatchPipelineStatus::FrameEncodingFailed;
            return result;
        }
    }

    const std::uint64_t first_child =
        plan.planned_children[0U].child_order_id.value();
    const std::uint64_t first_attempt =
        plan.planned_children[0U].dispatch_attempt_id;
    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        if (index > std::numeric_limits<std::uint64_t>::max() - first_child ||
            index > std::numeric_limits<std::uint64_t>::max() - first_attempt ||
            plan.planned_children[index].child_order_id.value() !=
                first_child + index ||
            plan.planned_children[index].dispatch_attempt_id !=
                first_attempt + index) {
            result.status = DispatchPipelineStatus::AuthorizationNotContiguous;
            return result;
        }
    }

    // Build optional TCA / full-replay batch BEFORE commit_sync so any capacity
    // error fails cleanly prior to advancing the durable commit log.
    recorder::DurableBatch tca_batch(
        recorder::DurabilityLane::Normal, metadata.producer_sequence);
    const bool capture_tca = commit_log_->captures_tca_batches();
    if (capture_tca) {
        tca_batch.set_leadership_epoch(policy_.leadership_epoch);
        tca_batch.set_configuration_generation(policy_.configuration_generation);
        if (!tca_batch.set_dispatch_authorization(
                recorder::DispatchAuthorization{
                    first_child, first_attempt, plan.allocation_count}) ||
            !build_tca_batch(
                risk_plan.delta,
                plan,
                pinned_views,
                std::span<const EncodedFrame>{
                    frames.data(), plan.allocation_count},
                metadata,
                tca_batch)) {
            result.status =
                DispatchPipelineStatus::CommitIntentCapacityExceeded;
            return result;
        }
    }

    DispatchCommitIntent commit_intent{};
    commit_intent.producer_sequence = metadata.producer_sequence;
    commit_intent.leadership_epoch = policy_.leadership_epoch;
    commit_intent.configuration_generation = policy_.configuration_generation;
    commit_intent.parent_order_id = parent.id.value();
    commit_intent.account_id = command.account_id;
    commit_intent.client_id = command.client_id;
    commit_intent.instrument_id = parent.instrument.value();
    commit_intent.side = parent.side;
    commit_intent.routing_intent = parent.intent;
    commit_intent.parent_quantity_units = parent.quantity.units;
    commit_intent.limit_price_units = parent.limit_price.units;
    commit_intent.first_child_id = first_child;
    commit_intent.first_attempt_id = first_attempt;
    commit_intent.child_count = static_cast<std::uint8_t>(plan.allocation_count);
    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        commit_intent.children[index] = DispatchCommitIntentChild{
            plan.allocations[index].venue.value(),
            plan.allocations[index].quantity.units,
            dispatch_child_binding_crc(frames[index].bytes(), plan.planned_children[index].cancel_wire.value()),
        };
    }
    std::array<std::byte, recorder::kMaximumCommitIntentBytes> intent_storage{};
    const std::size_t intent_bytes_size =
        encode_dispatch_commit_intent(commit_intent, intent_storage);
    if (intent_bytes_size == 0U) {
        result.status = DispatchPipelineStatus::CommitIntentCapacityExceeded;
        return result;
    }
    result.committed_intent_bytes = static_cast<std::uint16_t>(intent_bytes_size);
    const std::span<const std::byte> intent_bytes{
        intent_storage.data(), intent_bytes_size};

    result.commit_status = commit_log_->try_commit_sync(
        recorder::DurabilityLane::Normal,
        metadata.producer_sequence,
        policy_.leadership_epoch,
        policy_.configuration_generation,
        intent_bytes,
        result.receipt);
    if (result.commit_status != recorder::CommitStatus::Committed) {
        result.status = DispatchPipelineStatus::CommitRejected;
        return result;
    }
    if (!static_cast<bool>(result.receipt) ||
        result.receipt.commit_seq > commit_log_->durable_high_water() ||
        result.receipt.producer_sequence != metadata.producer_sequence ||
        result.receipt.leadership_epoch != policy_.leadership_epoch ||
        result.receipt.configuration_generation !=
            policy_.configuration_generation ||
        !recorder::verify_commit_receipt(result.receipt, intent_bytes)) {
        result.status = DispatchPipelineStatus::CommitReceiptInvalid;
        require_recovery(
            result.receipt,
            metadata.producer_sequence,
            RecoveryCommitPhase::DurableOnly,
            result.risk_commit_status,
            result.route_commit_status,
            result.unrouted_remainder,
            result.remainder_accounting_status);
        result.recovery = recovery_;
        return result;
    }
    if (capture_tca) {
        commit_log_->export_tca_batch(result.receipt, tca_batch);
    }

    result.risk_commit_status = route_kernel_->account_risk()->commit(risk_plan.delta);
    if (result.risk_commit_status != risk::RiskCommitStatus::Committed) {
        result.status = DispatchPipelineStatus::RiskCommitRejectedFailStop;
        require_recovery(
            result.receipt,
            metadata.producer_sequence,
            RecoveryCommitPhase::DurableOnly,
            result.risk_commit_status,
            result.route_commit_status,
            result.unrouted_remainder,
            result.remainder_accounting_status);
        result.recovery = recovery_;
        return result;
    }

    RecoveryCommitPhase route_failure_phase =
        RecoveryCommitPhase::RiskCommitted;
    if (plan.remainder) {
        const risk::RiskAccountingStatus release_status =
            route_kernel_->account_risk()->release(parent.id, plan.remainder);
        result.remainder_accounting_status = remainder_status(release_status);
        if (release_status != risk::RiskAccountingStatus::Applied) {
            result.status =
                DispatchPipelineStatus::RemainderReleaseRejectedFailStop;
            require_recovery(
                result.receipt,
                metadata.producer_sequence,
                RecoveryCommitPhase::RiskCommitted,
                result.risk_commit_status,
                result.route_commit_status,
                result.unrouted_remainder,
                result.remainder_accounting_status);
            result.recovery = recovery_;
            return result;
        }
        route_failure_phase = RecoveryCommitPhase::RiskAndRemainderReleased;
    }

    const dataplane::CommitResult route_commit = route_kernel_->commit(
        plan, pinned_views, metadata.commit_time_ns);
    result.route_commit_status = route_commit.status;
    if (!route_commit.committed()) {
        result.status = DispatchPipelineStatus::RouteCommitRejectedFailStop;
        require_recovery(
            result.receipt,
            metadata.producer_sequence,
            route_failure_phase,
            result.risk_commit_status,
            result.route_commit_status,
            result.unrouted_remainder,
            result.remainder_accounting_status);
        result.recovery = recovery_;
        return result;
    }

    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        if (!bindings[index]->queues->try_enqueue_normal(
                frames[index], result.receipt.commit_seq)) {
            result.status =
                DispatchPipelineStatus::QueueOwnershipInvariantFailStop;
            require_recovery(
                result.receipt,
                metadata.producer_sequence,
                RecoveryCommitPhase::RiskAndRouteCommitted,
                result.risk_commit_status,
                result.route_commit_status,
                result.unrouted_remainder,
                result.remainder_accounting_status);
            result.recovery = recovery_;
            return result;
        }
    }
    result.child_count = plan.allocation_count;
    result.status = DispatchPipelineStatus::Dispatched;
    return result;
}

bool DispatchPipeline::build_tca_batch(
    const risk::RiskDelta& risk_delta,
    const dataplane::RoutePlan& route_plan,
    const std::span<const dataplane::BookSlotView> pinned_views,
    const std::span<const EncodedFrame> frames,
    const DispatchRequestMetadata metadata,
    recorder::DurableBatch& batch) const noexcept {
    if (route_kernel_ == nullptr || route_kernel_->account_risk() == nullptr ||
        frames.size() != route_plan.allocation_count) {
        return false;
    }

    BatchWriter writer;
    if (!writer.put_u32(kDispatchSchemaMagic) ||
        !writer.put_u16(kDispatchRecordVersion) ||
        !writer.put_u64(metadata.producer_sequence) ||
        !writer.put_u64(policy_.leadership_epoch) ||
        !writer.put_u64(policy_.configuration_generation) ||
        !writer.put_u64(metadata.decision_time_ns) ||
        !writer.put_u64(metadata.commit_time_ns) ||
        !writer.put_u64(metadata.fence_time_ns) ||
        !write_risk_command(writer, risk_delta.command) ||
        !writer.put_u8(static_cast<std::uint8_t>(route_plan.parent.intent)) ||
        !append_record(
            batch, DispatchRecordType::ClientAccountCommand, writer)) {
        return false;
    }

    const risk::RiskKernelMetadata risk_metadata = route_kernel_->account_risk()->metadata();
    const risk::ScopeRiskCounters client_before =
        route_kernel_->account_risk()->client_counters(risk_delta.command.client_id);
    const risk::ScopeRiskCounters account_before =
        route_kernel_->account_risk()->account_counters(risk_delta.command.account_id);
    const auto planned_total = checked_add(
        route_plan.allocated, route_plan.remainder);
    const auto reservation_notional = checked_notional(
        risk_delta.command.limit_price, risk_delta.reservation_quantity);
    const auto released_notional = checked_notional(
        risk_delta.command.limit_price, route_plan.remainder);
    const auto final_notional = checked_notional(
        risk_delta.command.limit_price, route_plan.allocated);
    const auto client_quantity_after = checked_add(
        client_before.open_quantity, risk_delta.reservation_quantity);
    const auto account_quantity_after = checked_add(
        account_before.open_quantity, risk_delta.reservation_quantity);
    if (!client_before.found || !account_before.found || !planned_total ||
        *planned_total != risk_delta.reservation_quantity ||
        risk_delta.reservation_quantity != route_plan.parent.quantity ||
        !reservation_notional ||
        *reservation_notional != risk_delta.reservation_notional ||
        !released_notional || !final_notional ||
        released_notional->units > risk_delta.reservation_notional.units ||
        final_notional->units !=
            risk_delta.reservation_notional.units - released_notional->units ||
        risk_metadata.risk_generation != risk_delta.risk_generation ||
        risk_metadata.configuration_generation !=
            risk_delta.configuration_generation ||
        risk_metadata.kernel_state_generation !=
            risk_delta.kernel_state_generation ||
        !client_quantity_after || !account_quantity_after ||
        risk_delta.reservation_notional.units >
            std::numeric_limits<std::uint64_t>::max() -
                client_before.open_notional.units ||
        risk_delta.reservation_notional.units >
            std::numeric_limits<std::uint64_t>::max() -
                account_before.open_notional.units ||
        client_before.open_orders == std::numeric_limits<std::uint32_t>::max() ||
        account_before.open_orders == std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    const risk::ScopeRiskCounters client_full{
        true,
        *client_quantity_after,
        Notional{client_before.open_notional.units +
                 risk_delta.reservation_notional.units},
        client_before.open_orders + 1U,
        risk_delta.normal_tokens_after,
        risk_delta.cancel_tokens_after,
    };
    const risk::ScopeRiskCounters account_full{
        true,
        *account_quantity_after,
        Notional{account_before.open_notional.units +
                 risk_delta.reservation_notional.units},
        account_before.open_orders + 1U,
        0U,
        0U,
    };
    if (client_full.open_quantity < route_plan.remainder ||
        account_full.open_quantity < route_plan.remainder ||
        client_full.open_notional < *released_notional ||
        account_full.open_notional < *released_notional) {
        return false;
    }
    const risk::ScopeRiskCounters client_final{
        true,
        Quantity{client_full.open_quantity.units - route_plan.remainder.units},
        Notional{client_full.open_notional.units - released_notional->units},
        client_full.open_orders,
        client_full.normal_tokens,
        client_full.cancel_tokens,
    };
    const risk::ScopeRiskCounters account_final{
        true,
        Quantity{account_full.open_quantity.units - route_plan.remainder.units},
        Notional{account_full.open_notional.units - released_notional->units},
        account_full.open_orders,
        account_full.normal_tokens,
        account_full.cancel_tokens,
    };
    const std::uint64_t full_state_generation =
        risk_delta.kernel_state_generation + 1U;
    const std::uint64_t final_state_generation = route_plan.remainder
        ? full_state_generation + 1U
        : full_state_generation;
    const RemainderAccountingStatus expected_remainder_status =
        route_plan.remainder ? RemainderAccountingStatus::Applied
                             : RemainderAccountingStatus::NotRequired;
    writer.clear();
    if (!writer.put_u8(static_cast<std::uint8_t>(risk_delta.disposition)) ||
        !writer.put_u8(static_cast<std::uint8_t>(risk_delta.verdict)) ||
        !write_risk_command(writer, risk_delta.command) ||
        !writer.put_u64(risk_delta.command_fingerprint) ||
        !writer.put_u64(risk_delta.risk_generation) ||
        !writer.put_u64(risk_delta.configuration_generation) ||
        !writer.put_u64(risk_delta.kernel_state_generation) ||
        !writer.put_u64(risk_delta.monotonic_time_ns) ||
        !writer.put_u64(risk_delta.reservation_quantity.units) ||
        !writer.put_u64(risk_delta.reservation_notional.units) ||
        !writer.put_u32(risk_delta.normal_tokens_after) ||
        !writer.put_u32(risk_delta.cancel_tokens_after) ||
        !writer.put_u64(risk_delta.normal_refill_time_after) ||
        !writer.put_u64(risk_delta.cancel_refill_time_after) ||
        !writer.put_u64(risk_delta.authentication_tag) ||
        !writer.put_u64(risk_metadata.risk_generation) ||
        !writer.put_u64(risk_metadata.configuration_generation) ||
        !writer.put_u64(risk_metadata.kernel_state_generation) ||
        !writer.put_u64(risk_metadata.last_committed_monotonic_time_ns) ||
        !write_scope_counters(writer, client_before) ||
        !write_scope_counters(writer, client_full) ||
        !write_scope_counters(writer, account_before) ||
        !write_scope_counters(writer, account_full) ||
        !writer.put_bool(static_cast<bool>(route_plan.remainder)) ||
        !writer.put_u64(risk_delta.command.parent_order_id.value()) ||
        !writer.put_u64(route_plan.remainder.units) ||
        !writer.put_u64(released_notional->units) ||
        !writer.put_u8(static_cast<std::uint8_t>(expected_remainder_status)) ||
        !writer.put_u64(full_state_generation) ||
        !writer.put_u64(final_state_generation) ||
        !write_scope_counters(writer, client_final) ||
        !write_scope_counters(writer, account_final) ||
        !append_record(
            batch, DispatchRecordType::AccountClientRiskDelta, writer)) {
        return false;
    }

    writer.clear();
    if (!writer.put_u16(route_plan.candidate_pin_count)) {
        return false;
    }
    for (std::size_t index = 0U; index < route_plan.candidate_pin_count; ++index) {
        const dataplane::DataplaneCandidatePin& pin =
            route_plan.candidate_pins[index];
        if (!writer.put_u32(pin.market.venue.value()) ||
            !writer.put_u64(pin.market.adjacency_generation) ||
            !writer.put_bool(pin.market.book_version.has_value())) {
            return false;
        }
        if (pin.market.book_version &&
            !write_book_version(writer, *pin.market.book_version)) {
            return false;
        }
        if (!writer.put_u64(pin.feed_epoch) ||
            !writer.put_u64(pin.source_health_generation) ||
            !writer.put_u64(pin.tx_credit_generation) ||
            !writer.put_u64(pin.throttle_generation) ||
            !writer.put_u32(pin.normal_tx_credits) ||
            !writer.put_u32(pin.cancel_reserved_tx_credits) ||
            !writer.put_u32(pin.throttle_credits) ||
            !write_adaptive_policy_overlay(writer, pin.adaptive_policy) ||
            !write_view_metadata(
                writer, find_view(pinned_views, pin.market.venue))) {
            return false;
        }
    }
    const std::size_t slice_count_offset = writer.reserve_u16();
    std::uint16_t slice_count{};
    for (std::size_t pin_index = 0U;
         pin_index < route_plan.candidate_pin_count;
         ++pin_index) {
        const dataplane::BookSlotView* const view = find_view(
            pinned_views,
            route_plan.candidate_pins[pin_index].market.venue);
        if (view == nullptr || !view->has_book) {
            continue;
        }
        const bool consume_asks = route_plan.parent.side == Side::Buy;
        const std::uint16_t available =
            consume_asks ? view->book.ask_count : view->book.bid_count;
        const std::uint16_t recorded =
            route_plan.parent.intent == RoutingIntent::PassiveGTC
            ? std::min<std::uint16_t>(available, 1U)
            : available;
        for (std::uint16_t level = 0U; level < recorded; ++level) {
            if (slice_count == kMaximumRecordedDepthSlices) {
                return false;
            }
            const md::Level& depth = consume_asks
                ? view->book.asks[level]
                : view->book.bids[level];
            if (!write_depth_slice(
                    writer,
                    view->venue,
                    consume_asks ? Side::Sell : Side::Buy,
                    level,
                    depth)) {
                return false;
            }
            ++slice_count;
        }
    }
    if (!writer.patch_u16(slice_count_offset, slice_count) ||
        !append_record(
            batch, DispatchRecordType::PinnedRouteInputs, writer)) {
        return false;
    }

    const dataplane::InstrumentRiskCounters instrument_before =
        route_kernel_->instrument_counters(route_plan.parent.instrument);
    const auto projected_gross = checked_add(
        instrument_before.gross_outstanding, route_plan.allocated);
    writer.clear();
    if (!instrument_before.found || !projected_gross ||
        instrument_before.open_parents ==
            std::numeric_limits<std::uint64_t>::max() ||
        route_plan.allocation_count >
            std::numeric_limits<std::uint64_t>::max() -
                instrument_before.open_children ||
        !writer.put_u64(route_plan.kernel_state_generation) ||
        !writer.put_u64(route_plan.candidate_table_generation) ||
        !writer.put_u64(route_plan.risk_generation) ||
        !writer.put_u64(route_plan.monotonic_decision_time_ns) ||
        !writer.put_u64(route_plan.next_child_order_id) ||
        !writer.put_u64(route_plan.next_dispatch_attempt_id) ||
        !writer.put_u64(instrument_before.gross_outstanding.units) ||
        !writer.put_u64(projected_gross->units) ||
        !writer.put_u64(instrument_before.open_parents) ||
        !writer.put_u64(instrument_before.open_parents + 1U) ||
        !writer.put_u64(instrument_before.open_children) ||
        !writer.put_u64(
            instrument_before.open_children + route_plan.allocation_count) ||
        !writer.put_u64(route_plan.allocated.units) ||
        !writer.put_u64(route_plan.remainder.units) ||
        !writer.put_u8(static_cast<std::uint8_t>(route_plan.remainder_reason)) ||
        !writer.put_u8(static_cast<std::uint8_t>(route_plan.reject_reason)) ||
        !writer.put_bool(route_plan.observed_truncated_depth) ||
        !writer.put_u16(route_plan.exclusion_count)) {
        return false;
    }
    for (std::size_t index = 0U; index < route_plan.exclusion_count; ++index) {
        if (!writer.put_u32(route_plan.exclusions[index].venue.value()) ||
            !writer.put_u8(static_cast<std::uint8_t>(
                route_plan.exclusions[index].reason))) {
            return false;
        }
    }
    if (!writer.put_u16(route_plan.allocation_count)) {
        return false;
    }
    for (std::size_t index = 0U; index < route_plan.allocation_count; ++index) {
        const ChildAllocation& allocation = route_plan.allocations[index];
        const dataplane::PlannedChild& child =
            route_plan.planned_children[index];
        const dataplane::VenueRiskCounters venue_before =
            route_kernel_->venue_counters(allocation.venue);
        const auto venue_after = checked_add(
            venue_before.outstanding, allocation.quantity);
        if (!venue_before.found || !venue_after ||
            child.cancel_wire.size > child.cancel_wire.bytes.size() ||
            child.wire_identity.size > child.wire_identity.bytes.size() ||
            !writer.put_u32(allocation.venue.value()) ||
            !writer.put_u64(allocation.quantity.units) ||
            !writer.put_i64(allocation.limit_price.units) ||
            !writer.put_u64(allocation.venue_quantity.units) ||
            !writer.put_i64(allocation.venue_limit_price.units) ||
            !writer.put_u32(allocation.allocation_order) ||
            !writer.put_u64(allocation.adjacency_generation) ||
            !write_book_version(writer, allocation.book_version) ||
            !writer.put_u64(venue_before.outstanding.units) ||
            !writer.put_u64(venue_after->units) ||
            !writer.put_u32(venue_before.reserved_normal_tx_credits) ||
            !writer.put_u32(venue_before.reserved_cancel_tx_credits) ||
            !writer.put_u32(venue_before.reserved_throttle_credits) ||
            !writer.put_u64(child.child_order_id.value()) ||
            !writer.put_u64(child.dispatch_attempt_id) ||
            !writer.put_u8(child.wire_identity.size) ||
            !writer.put_bytes({
                child.wire_identity.bytes.data(), child.wire_identity.size}) ||
            !writer.put_u8(child.cancel_wire.size) || !writer.put_bytes(child.cancel_wire.value()) ||
            !writer.put_u64(child.tx_credit_generation) ||
            !writer.put_u64(child.throttle_generation) ||
            !writer.put_u16(child.normal_tx_credit_delta) ||
            !writer.put_u16(child.cancel_tx_credit_delta) ||
            !writer.put_u16(child.throttle_credit_delta)) {
            return false;
        }
    }
    if (!append_record(
            batch, DispatchRecordType::RouteDecision, writer)) {
        return false;
    }

    writer.clear();
    if (!writer.put_u16(route_plan.allocation_count)) {
        return false;
    }
    for (std::size_t index = 0U; index < route_plan.allocation_count; ++index) {
        const dataplane::PlannedChild& child =
            route_plan.planned_children[index];
        const EncodedFrame& frame = frames[index];
        if (!frame.valid() ||
            child.wire_identity.size > child.wire_identity.bytes.size() ||
            !writer.put_u32(frame.venue_id) ||
            !writer.put_u64(frame.child_id) ||
            !writer.put_u64(frame.dispatch_attempt_id) ||
            !writer.put_u64(frame.leadership_epoch) ||
            !writer.put_u64(frame.configuration_generation) ||
            !writer.put_u8(static_cast<std::uint8_t>(frame.dispatch_class)) ||
            !writer.put_u8(child.wire_identity.size) ||
            !writer.put_bytes({
                child.wire_identity.bytes.data(), child.wire_identity.size}) ||
            !writer.put_u16(frame.size) || !writer.put_bytes(frame.bytes())) {
            return false;
        }
    }
    if (!writer.put_u16(route_plan.allocation_count)) {
        return false;
    }
    for (std::size_t index{}; index < route_plan.allocation_count; ++index) {
        const dataplane::PlannedChild& child =
            route_plan.planned_children[index];
        const EncodedFrame& frame = frames[index];
        if (child.venue_session_id == 0U ||
            child.venue_session_epoch == 0U ||
            child.ownership_generation == 0U ||
            child.wire_identity.size == 0U ||
            child.wire_identity.size > child.wire_identity.bytes.size() ||
            frame.venue_id != route_plan.allocations[index].venue.value() ||
            frame.child_id != child.child_order_id.value() ||
            frame.dispatch_attempt_id != child.dispatch_attempt_id ||
            !writer.put_u32(frame.venue_id) ||
            !writer.put_u64(frame.child_id) ||
            !writer.put_u64(child.venue_session_id) ||
            !writer.put_u64(child.venue_session_epoch) ||
            !writer.put_u64(child.ownership_generation) ||
            !writer.put_u64(child.dispatch_attempt_id) ||
            !writer.put_u8(child.wire_identity.size) ||
            !writer.put_bytes(child.wire_identity.value())) {
            return false;
        }
    }
    return append_record(
               batch, DispatchRecordType::ExactChildFrames, writer) &&
        batch.valid();
}

TxOwner::TxOwner(
    VenueTxQueues& queues,
    IOrderEntrySession& session) noexcept
    : queues_(&queues), session_(&session) {}

TxPollResult TxOwner::try_pending(
    AuthorizedFrame& pending,
    bool& has_pending,
    const bool cancel) noexcept {
    if (!has_pending || session_ == nullptr) {
        return TxPollResult::Idle;
    }
    const SendResult sent =
        session_->try_send(pending.frame, pending.commit_seq);
    if (sent == SendResult::Sent) {
        has_pending = false;
        if (cancel) {
            ++statistics_.sent_cancel;
            return TxPollResult::SentCancel;
        }
        ++statistics_.sent_normal;
        return TxPollResult::SentNormal;
    }
    if (sent == SendResult::WouldBlock) {
        ++statistics_.backpressured;
        return TxPollResult::Backpressured;
    }
    has_pending = false;
    ++statistics_.rejected;
    statistics_.last_rejection = sent;
    require_recovery(pending, sent, cancel);
    return TxPollResult::RecoveryRequired;
}

TxPollResult TxOwner::poll_once() noexcept {
    ++statistics_.poll_iterations;
    if (queues_ == nullptr || session_ == nullptr) {
        ++statistics_.rejected;
        statistics_.last_rejection = SendResult::TransportFailure;
        return TxPollResult::Rejected;
    }

    if (recovery_.required &&
        (recovery_.cancel_or_reconcile ||
         recovery_.delivery_ambiguous || recovery_.session_fatal)) {
        return TxPollResult::RecoveryRequired;
    }

    if (!has_pending_cancel_) {
        has_pending_cancel_ = queues_->try_pop_cancel(pending_cancel_);
    }
    if (has_pending_cancel_) {
        return try_pending(pending_cancel_, has_pending_cancel_, true);
    }

    if (recovery_.required) {
        return TxPollResult::RecoveryRequired;
    }

    if (!has_pending_normal_) {
        has_pending_normal_ = queues_->try_pop_normal(pending_normal_);
    }
    if (has_pending_normal_) {
        return try_pending(pending_normal_, has_pending_normal_, false);
    }
    return TxPollResult::Idle;
}

void TxOwner::run_until_stopped(
    const std::atomic<bool>& stop_requested) noexcept {
    while (!stop_requested.load(std::memory_order_acquire)) {
        static_cast<void>(poll_once());
    }
}

TxOwnerStatistics TxOwner::statistics() const noexcept {
    return statistics_;
}

bool TxOwner::recovery_required() const noexcept {
    return recovery_.required;
}

TxRecoveryRequirement TxOwner::recovery_requirement() const noexcept {
    return recovery_;
}

void TxOwner::require_recovery(
    const AuthorizedFrame& frame,
    const SendResult rejection,
    const bool cancel) noexcept {
    if (recovery_.required) {
        return;
    }
    recovery_ = TxRecoveryRequirement{
        true,
        rejection == SendResult::TransportClosed ||
            rejection == SendResult::TransportFailure,
        rejection == SendResult::WrongVenue,
        cancel,
        frame.commit_seq,
        frame.frame.leadership_epoch,
        frame.frame.configuration_generation,
        frame.frame.venue_id,
        frame.frame.child_id,
        frame.frame.dispatch_attempt_id,
        frame.frame.venue_session_id,
        frame.frame.venue_session_epoch,
        frame.frame.ownership_generation,
        frame.lane,
        rejection,
    };
}

}  // namespace sorx::fastpath
