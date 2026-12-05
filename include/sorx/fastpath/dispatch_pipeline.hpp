#pragma once

#include "sorx/dataplane/route_kernel.hpp"
#include "sorx/dataplane/spsc_ring.hpp"
#include "sorx/fastpath/contracts.hpp"
#include "sorx/risk/risk_kernel.hpp"

#include <array>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace sorx::fastpath {

inline constexpr std::size_t kMaximumDispatchVenues =
    dataplane::kMaximumDataplaneVenues;
inline constexpr std::size_t kNormalVenueQueueCapacity = 64U;
inline constexpr std::size_t kCancelVenueQueueCapacity = 16U;
inline constexpr std::size_t kMaximumRecordedDepthSlices = 64U;

enum class DispatchRecordType : std::uint16_t {
    ClientAccountCommand = 0x1201U,
    AccountClientRiskDelta = 0x1202U,
    PinnedRouteInputs = 0x1203U,
    RouteDecision = 0x1204U,
    ExactChildFrames = 0x1205U,
};

inline constexpr std::uint16_t kDispatchRecordVersion = 2U;
inline constexpr std::uint32_t kDispatchSchemaMagic = 0x53524450U;  // SRDP

// Compact synchronous pre-TX intent record constants (<= 128 B for 1-2 child
// decisions and cancels).
inline constexpr std::uint32_t kCommitIntentMagic = 0x53524349U;  // SRCI
inline constexpr std::uint8_t kCommitIntentVersion = 2U;
inline constexpr std::uint8_t kDispatchCommitIntentKind = 1U;
inline constexpr std::uint8_t kCancelCommitIntentKind = 2U;

inline constexpr std::size_t kDispatchCommitIntentHeaderBytes = 92U;
inline constexpr std::size_t kDispatchCommitIntentChildBytes = 16U;
inline constexpr std::size_t kOneChildDispatchIntentBytes =
    kDispatchCommitIntentHeaderBytes + kDispatchCommitIntentChildBytes;
inline constexpr std::size_t kTwoChildDispatchIntentBytes =
    kDispatchCommitIntentHeaderBytes + 2U * kDispatchCommitIntentChildBytes;
inline constexpr std::size_t kCancelCommitIntentBytes = 88U;

static_assert(
    kOneChildDispatchIntentBytes <= recorder::kHotPathCommitIntentMaxBytes);
static_assert(
    kTwoChildDispatchIntentBytes <= recorder::kHotPathCommitIntentMaxBytes);
static_assert(kCancelCommitIntentBytes <= recorder::kHotPathCommitIntentMaxBytes);

[[nodiscard]] std::uint32_t dispatch_child_binding_crc(
    std::span<const std::byte> frame, std::span<const std::byte> cancel_wire) noexcept;

struct DispatchCommitIntentChild final {
    std::uint32_t venue_id{};
    std::uint64_t quantity_units{};
    std::uint32_t binding_crc32c{};
};

struct DispatchCommitIntent final {
    std::uint64_t producer_sequence{};
    std::uint64_t leadership_epoch{};
    std::uint64_t configuration_generation{};
    std::uint64_t parent_order_id{};
    std::uint64_t account_id{};
    std::uint64_t client_id{};
    std::uint32_t instrument_id{};
    Side side{Side::Buy};
    RoutingIntent routing_intent{RoutingIntent::AggressiveIOC};
    std::uint64_t parent_quantity_units{};
    std::int64_t limit_price_units{};
    std::uint64_t first_child_id{};
    std::uint64_t first_attempt_id{};
    std::uint8_t child_count{};
    std::array<DispatchCommitIntentChild, dataplane::kMaximumCandidatesPerInstrument>
        children{};
};

[[nodiscard]] std::size_t encode_dispatch_commit_intent(
    const DispatchCommitIntent& intent,
    std::span<std::byte> destination) noexcept;

struct AuthorizedFrame final {
    EncodedFrame frame{};
    recorder::CommitSeq commit_seq{};
    recorder::DurabilityLane lane{recorder::DurabilityLane::Normal};
};

static_assert(std::is_trivially_copyable_v<AuthorizedFrame>);
static_assert(sizeof(AuthorizedFrame) <= 10U * 64U);

// One coordinator is the sole producer and one pinned TxOwner is the sole
// consumer. Cancellation/reconciliation capacity is physically independent
// from new/replacement capacity, so saturation of the latter cannot block the
// former.
class VenueTxQueues final {
public:
    [[nodiscard]] bool try_enqueue_normal(
        const EncodedFrame& frame,
        recorder::CommitSeq commit_seq) noexcept;
    [[nodiscard]] bool try_enqueue_cancel(
        const EncodedFrame& frame,
        recorder::CommitSeq commit_seq) noexcept;

    [[nodiscard]] bool try_pop_normal(AuthorizedFrame& output) noexcept;
    [[nodiscard]] bool try_pop_cancel(AuthorizedFrame& output) noexcept;

    [[nodiscard]] std::size_t normal_size_approx() const noexcept;
    [[nodiscard]] std::size_t cancel_size_approx() const noexcept;
    [[nodiscard]] std::size_t normal_available_approx() const noexcept;
    [[nodiscard]] std::size_t cancel_available_approx() const noexcept;

private:
    dataplane::SpscRing<AuthorizedFrame, kNormalVenueQueueCapacity> normal_{};
    dataplane::SpscRing<AuthorizedFrame, kCancelVenueQueueCapacity> cancel_{};
};

enum class FrameEncodeStatus : std::uint8_t {
    Encoded,
    InvalidInput,
    Unsupported,
    BufferTooSmall,
    Failed,
};

struct FrameEncodeResult final {
    FrameEncodeStatus status{FrameEncodeStatus::Failed};
    std::uint16_t size{};

    [[nodiscard]] constexpr bool encoded() const noexcept {
        return status == FrameEncodeStatus::Encoded && size != 0U;
    }
};

class IChildFrameEncoder {
public:
    virtual ~IChildFrameEncoder() = default;
    [[nodiscard]] virtual FrameEncodeResult encode_new(
        const ParentOrder& parent,
        const ChildAllocation& allocation,
        const dataplane::PlannedChild& child,
        std::span<std::byte> destination) noexcept = 0;
};

struct VenueDispatchBinding final {
    VenueId venue{};
    VenueTxQueues* queues{};
    IChildFrameEncoder* encoder{};
};

enum class VenueRegistrationStatus : std::uint8_t {
    Registered,
    InvalidBinding,
    DuplicateVenue,
    CapacityExceeded,
    RegistrySealed,
};

struct VenueLookup final {
    const VenueDispatchBinding* binding{};
    std::uint16_t index{};

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return binding != nullptr;
    }
};

class FixedVenueRegistry final {
public:
    [[nodiscard]] VenueRegistrationStatus register_venue(
        VenueId venue,
        VenueTxQueues& queues,
        IChildFrameEncoder& encoder) noexcept;
    [[nodiscard]] bool seal() noexcept;

    [[nodiscard]] VenueLookup find(VenueId venue) const noexcept;
    [[nodiscard]] bool sealed() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;

private:
    std::array<VenueDispatchBinding, kMaximumDispatchVenues> bindings_{};
    std::uint16_t count_{};
    bool sealed_{};
};

struct DispatchPipelinePolicy final {
    std::uint64_t leadership_epoch{};
    std::uint64_t configuration_generation{};
};

struct DispatchRequestMetadata final {
    std::uint64_t producer_sequence{};
    std::uint64_t decision_time_ns{};
    std::uint64_t commit_time_ns{};
    std::uint64_t fence_time_ns{};
};

enum class DispatchPipelineStatus : std::uint8_t {
    Dispatched,
    InvalidRequest,
    FailStopped,
    RegistryNotReady,
    RiskDuplicateReplay,
    RiskDuplicateConflict,
    RiskRejected,
    GenerationMismatch,
    RouteRejected,
    VenueUnavailable,
    NormalQueueCapacityUnavailable,
    FrameEncodingFailed,
    AuthorizationNotContiguous,
    CommitIntentCapacityExceeded,
    CommitRejected,
    CommitReceiptInvalid,
    RiskCommitRejectedFailStop,
    RouteCommitRejectedFailStop,
    QueueOwnershipInvariantFailStop,
    RemainderReleaseRejectedFailStop,
    RemainderAccountingPreflightRejected,
};

enum class RecoveryCommitPhase : std::uint8_t {
    None = 0U,
    DurableOnly = 1U,
    RiskCommitted = 2U,
    RiskAndRouteCommitted = 3U,
    RiskAndRemainderReleased = 4U,
};

enum class RemainderAccountingStatus : std::uint8_t {
    NotRequired = 0U,
    Pending = 1U,
    Applied = 2U,
    ParentNotFound = 3U,
    InvalidQuantity = 4U,
    QuantityExceedsReservation = 5U,
    InvariantViolation = 6U,
    GenerationExhausted = 7U,
    RecoveryOnly = 8U,
};

struct DispatchRecoveryRequirement final {
    bool required{};
    bool durable_locator_complete{};
    recorder::CommitSeq commit_seq{};
    std::uint64_t producer_sequence{};
    RecoveryCommitPhase applied_phase{RecoveryCommitPhase::None};
    risk::RiskCommitStatus risk_commit_status{
        risk::RiskCommitStatus::NotCommittable};
    dataplane::CommitStatus route_commit_status{
        dataplane::CommitStatus::InvalidPlan};
    Quantity unrouted_remainder{};
    RemainderAccountingStatus remainder_accounting_status{
        RemainderAccountingStatus::NotRequired};
    recorder::HashChainDigest record_hash{};

    constexpr auto operator<=>(
        const DispatchRecoveryRequirement&) const noexcept = default;
};

struct DispatchPipelineResult final {
    DispatchPipelineStatus status{DispatchPipelineStatus::InvalidRequest};
    risk::RiskPlanDisposition risk_disposition{
        risk::RiskPlanDisposition::Invalid};
    risk::RiskVerdict risk_verdict{risk::RiskVerdict::InvalidCommand};
    risk::RiskCommitStatus risk_commit_status{
        risk::RiskCommitStatus::NotCommittable};
    dataplane::PlanStatus route_plan_status{
        dataplane::PlanStatus::InvalidInput};
    dataplane::CommitStatus route_commit_status{
        dataplane::CommitStatus::InvalidPlan};
    FrameEncodeStatus encode_status{FrameEncodeStatus::Failed};
    recorder::CommitStatus commit_status{recorder::CommitStatus::InvalidIntent};
    recorder::CommitReceipt receipt{};
    std::uint16_t committed_intent_bytes{};
    std::uint16_t child_count{};
    Quantity unrouted_remainder{};
    RemainderAccountingStatus remainder_accounting_status{
        RemainderAccountingStatus::NotRequired};
    DispatchRecoveryRequirement recovery{};

    [[nodiscard]] constexpr bool dispatched() const noexcept {
        return status == DispatchPipelineStatus::Dispatched;
    }
};

// Single-owner composition of account/client pre-trade risk, route/venue risk
// reservation, synchronous compact commit-before-TX, optional TCA batch export,
// and native TX queues.
class DispatchPipeline final {
public:
    DispatchPipeline(
        dataplane::RouteKernel& route_kernel,
        recorder::ICommitLog& commit_log,
        const FixedVenueRegistry& venues,
        DispatchPipelinePolicy policy) noexcept;

    [[nodiscard]] DispatchPipelineResult try_dispatch(
        const risk::RiskCommand& command,
        const ParentOrder& parent,
        std::span<const dataplane::BookSlotView> pinned_views,
        DispatchRequestMetadata metadata) noexcept;

    [[nodiscard]] bool fail_stopped() const noexcept;
    [[nodiscard]] DispatchRecoveryRequirement recovery_requirement()
        const noexcept;

private:
    [[nodiscard]] bool build_tca_batch(
        const risk::RiskDelta& risk_delta,
        const dataplane::RoutePlan& route_plan,
        std::span<const dataplane::BookSlotView> pinned_views,
        std::span<const EncodedFrame> frames,
        DispatchRequestMetadata metadata,
        recorder::DurableBatch& batch) const noexcept;

    void require_recovery(
        const recorder::CommitReceipt& receipt,
        std::uint64_t fallback_producer_sequence,
        RecoveryCommitPhase applied_phase,
        risk::RiskCommitStatus risk_status,
        dataplane::CommitStatus route_status,
        Quantity unrouted_remainder,
        RemainderAccountingStatus remainder_status) noexcept;

    dataplane::RouteKernel* route_kernel_{};
    recorder::ICommitLog* commit_log_{};
    const FixedVenueRegistry* venues_{};
    DispatchPipelinePolicy policy_{};
    DispatchRecoveryRequirement recovery_{};
};

enum class TxPollResult : std::uint8_t {
    Idle,
    SentCancel,
    SentNormal,
    Backpressured,
    Rejected,
    RecoveryRequired,
};

struct TxRecoveryRequirement final {
    bool required{};
    bool delivery_ambiguous{};
    bool session_fatal{};
    bool cancel_or_reconcile{};
    recorder::CommitSeq commit_seq{};
    std::uint64_t leadership_epoch{};
    std::uint64_t configuration_generation{};
    std::uint32_t venue_id{};
    std::uint64_t child_id{};
    std::uint64_t dispatch_attempt_id{};
    std::uint64_t venue_session_id{};
    std::uint64_t venue_session_epoch{};
    std::uint64_t ownership_generation{};
    recorder::DurabilityLane lane{recorder::DurabilityLane::Normal};
    SendResult rejection{SendResult::Sent};

    constexpr auto operator<=>(
        const TxRecoveryRequirement&) const noexcept = default;
};

struct TxOwnerStatistics final {
    std::uint64_t poll_iterations{};
    std::uint64_t sent_cancel{};
    std::uint64_t sent_normal{};
    std::uint64_t backpressured{};
    std::uint64_t rejected{};
    SendResult last_rejection{SendResult::Sent};
};

// Dedicated pinned owner. Drains the independent cancel ring ahead of normal
// orders and sends through a commit-gated order-entry session.
class TxOwner final {
public:
    TxOwner(
        VenueTxQueues& queues,
        IOrderEntrySession& session) noexcept;

    [[nodiscard]] TxPollResult poll_once() noexcept;
    void run_until_stopped(
        const std::atomic<bool>& stop_requested) noexcept;

    [[nodiscard]] TxOwnerStatistics statistics() const noexcept;
    [[nodiscard]] bool recovery_required() const noexcept;
    [[nodiscard]] TxRecoveryRequirement recovery_requirement() const noexcept;

private:
    [[nodiscard]] TxPollResult try_pending(
        AuthorizedFrame& pending,
        bool& has_pending,
        bool cancel) noexcept;
    void require_recovery(
        const AuthorizedFrame& frame,
        SendResult rejection,
        bool cancel) noexcept;

    VenueTxQueues* queues_{};
    IOrderEntrySession* session_{};
    AuthorizedFrame pending_cancel_{};
    AuthorizedFrame pending_normal_{};
    bool has_pending_cancel_{};
    bool has_pending_normal_{};
    TxOwnerStatistics statistics_{};
    TxRecoveryRequirement recovery_{};
};

}  // namespace sorx::fastpath
