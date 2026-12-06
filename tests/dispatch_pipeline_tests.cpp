#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/fastpath/dispatch_pipeline.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace allocation_probe {

std::atomic<bool> armed{false};
std::atomic<std::size_t> count{0U};

void record() noexcept {
    if (armed.load(std::memory_order_relaxed)) {
        count.fetch_add(1U, std::memory_order_relaxed);
    }
}

[[nodiscard]] void* allocate(const std::size_t size) {
    record();
    if (void* const value = std::malloc(size == 0U ? 1U : size)) {
        return value;
    }
    throw std::bad_alloc{};
}

[[nodiscard]] void* allocate_aligned(
    const std::size_t size,
    const std::size_t alignment) {
    record();
#if defined(_MSC_VER)
    if (void* const value =
            _aligned_malloc(size == 0U ? 1U : size, alignment)) {
        return value;
    }
#else
    const std::size_t nonzero = size == 0U ? 1U : size;
    const std::size_t rounded =
        ((nonzero + alignment - 1U) / alignment) * alignment;
    if (void* const value = std::aligned_alloc(alignment, rounded)) {
        return value;
    }
#endif
    throw std::bad_alloc{};
}

void deallocate_aligned(void* const memory) noexcept {
#if defined(_MSC_VER)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

class Scope final {
public:
    Scope() noexcept {
        count.store(0U, std::memory_order_relaxed);
        armed.store(true, std::memory_order_relaxed);
    }

    ~Scope() { armed.store(false, std::memory_order_relaxed); }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    [[nodiscard]] std::size_t allocations() const noexcept {
        return count.load(std::memory_order_relaxed);
    }
};

}  // namespace allocation_probe

void* operator new(const std::size_t size) {
    return allocation_probe::allocate(size);
}

void* operator new[](const std::size_t size) {
    return allocation_probe::allocate(size);
}

void operator delete(void* const memory) noexcept { std::free(memory); }
void operator delete[](void* const memory) noexcept { std::free(memory); }
void operator delete(void* const memory, const std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* const memory, const std::size_t) noexcept {
    std::free(memory);
}

void* operator new(
    const std::size_t size,
    const std::align_val_t alignment) {
    return allocation_probe::allocate_aligned(
        size, static_cast<std::size_t>(alignment));
}

void* operator new[](
    const std::size_t size,
    const std::align_val_t alignment) {
    return allocation_probe::allocate_aligned(
        size, static_cast<std::size_t>(alignment));
}

void operator delete(
    void* const memory,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

void operator delete[](
    void* const memory,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

void operator delete(
    void* const memory,
    const std::size_t,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

void operator delete[](
    void* const memory,
    const std::size_t,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

namespace {

using namespace sorx;
using namespace sorx::dataplane;
using namespace sorx::fastpath;

constexpr VenueId kVenueOne{1U};
constexpr VenueId kVenueTwo{2U};
constexpr InstrumentId kInstrument{11U};
constexpr risk::ClientId kClient = 1U;
constexpr risk::AccountId kAccount = 10U;
constexpr std::uint64_t kRiskGeneration = 7U;
constexpr std::uint64_t kLeadershipEpoch = 5U;
constexpr std::uint64_t kConfigurationGeneration = 13U;

[[nodiscard]] RouteConfig route(
    const VenueId venue,
    const std::uint32_t priority) {
    RouteConfig output;
    output.venue = venue;
    output.instrument = kInstrument;
    output.venue_name = venue == kVenueOne ? "VENUE_ONE" : "VENUE_TWO";
    output.canonical_symbol = "TEST";
    output.wire_symbol = venue == kVenueOne ? "TEST1" : "TEST2";
    output.capabilities = VenueCapabilities{true, true};
    output.allocation_cap = Quantity{100U};
    output.aggressive_priority = priority;
    output.passive_priority = priority;
    output.configured_latency_ns = 100U + priority;
    return output;
}

[[nodiscard]] std::shared_ptr<const CandidateTable> candidate_table() {
    RouteRib rib;
    std::vector<RouteValidationError> errors;
    assert(rib.replace_all(
        std::vector<RouteConfig>{route(kVenueOne, 1U), route(kVenueTwo, 2U)},
        errors));
    assert(errors.empty());
    FibCompiler compiler;
    return compiler.compile(rib);
}

[[nodiscard]] CoreConfiguration make_route_configuration() {
    CoreConfiguration output;
    output.maximum_aggressive_venues = 2U;
    output.risk.generation = kRiskGeneration;

    InstrumentRiskLimit instrument;
    instrument.instrument = kInstrument;
    instrument.maximum_parent_quantity = Quantity{1'000U};
    instrument.maximum_child_quantity = Quantity{1'000U};
    instrument.maximum_parent_notional = Notional{1'000'000'000U};
    instrument.maximum_child_notional = Notional{1'000'000'000U};
    instrument.minimum_price = Price{1};
    instrument.maximum_price = Price{1'000'000};
    instrument.maximum_open_parents = 100U;
    instrument.maximum_open_children = 100U;
    instrument.maximum_gross_outstanding = Quantity{10'000U};
    output.algorithms.push_back({instrument.instrument, RoutingAlgorithm::PricePriority});
    output.risk.instruments.push_back(instrument);
    output.risk.venues.push_back(
        VenueRiskLimit{kVenueOne, true, Quantity{10'000U}});
    output.risk.venues.push_back(
        VenueRiskLimit{kVenueTwo, true, Quantity{10'000U}});
    return output;
}

[[nodiscard]] risk::RiskLimits make_risk_limits() noexcept {
    return risk::RiskLimits{
        Quantity{100U},
        Notional{1'000'000U},
        Quantity{1'000U},
        Notional{10'000'000U},
        100U,
        Price{1},
        Price{1'000'000}};
}

[[nodiscard]] std::array<risk::AccountRiskConfig, 1U>
account_configuration() noexcept {
    return {risk::AccountRiskConfig{
        kAccount, risk::RiskPermission::NewAndCancel, make_risk_limits()}};
}

[[nodiscard]] std::array<risk::ClientRiskConfig, 1U>
client_configuration() noexcept {
    return {risk::ClientRiskConfig{
        kClient,
        kAccount,
        risk::RiskPermission::NewAndCancel,
        make_risk_limits(),
        {100U, 1U, 1'000U},
        {20U, 1U, 1'000U}}};
}

[[nodiscard]] risk::RiskKernelConfig make_risk_configuration() noexcept {
    return risk::RiskKernelConfig{
        kRiskGeneration,
        kConfigurationGeneration,
        {0x0123456789abcdefULL, 0xfedcba9876543210ULL},
        4U,
        4U,
        16U,
        32U,
        4U};
}

[[nodiscard]] BookSlotView live_view(
    const VenueId venue,
    const Price ask,
    const Quantity ask_quantity) {
    md::BookView book;
    book.venue = venue;
    book.channel = ChannelId{1U};
    book.profile = ProfileId{1U};
    book.instrument = kInstrument;
    assert(book.push_bid(
        md::Level{Price{ask.units - 2}, Quantity{10U}, 1U}));
    assert(book.push_ask(md::Level{ask, ask_quantity, 1U}));
    book.feed_session_epoch = 3U;
    book.recovery_generation = 1U;
    book.view_generation = 1U;
    book.last_applied_sequence = 1U;
    book.next_sequence = 2U;
    book.exchange_timestamp_ns = 900;
    book.local_receive_time_ns = 1'000U;
    book.local_publication_time_ns = 1'010U;
    book.feed_state = MarketDataState::Live;
    book.trading_state = InstrumentState::Trading;
    assert(book.valid());

    BookSlotView output;
    output.venue = venue;
    output.instrument = kInstrument;
    output.adjacency_generation = 9U;
    output.book = book;
    output.market_data_state = MarketDataState::Live;
    output.order_entry_state = OrderEntryState::Ready;
    output.egress_state = EgressState::Ready;
    output.instrument_state = InstrumentState::Trading;
    output.feed_epoch = book.feed_session_epoch;
    output.source_health_generation = 5U;
    output.monotonic_receive_time_ns = 1'000U;
    output.monotonic_publication_time_ns = 1'010U;
    output.maximum_quote_age_ns = 100U;
    output.tx_credit_generation = 4U;
    output.throttle_generation = 8U;
    output.normal_tx_credits = 2U;
    output.cancel_reserved_tx_credits = 2U;
    output.throttle_credits = 4U;
    output.has_book = true;
    output.source_healthy = true;
    output.conversion_compatible = true;
    output.risk_allowed = true;
    assert(output.valid());
    return output;
}

[[nodiscard]] std::array<BookSlotView, 2U> live_views() {
    return {
        live_view(kVenueOne, Price{100}, Quantity{4U}),
        live_view(kVenueTwo, Price{101}, Quantity{6U}),
    };
}

[[nodiscard]] ParentOrder make_parent(
    const std::uint64_t parent_id = 1U,
    const std::uint64_t quantity = 10U,
    const Price limit = Price{101}) noexcept {
    return ParentOrder{
        ParentOrderId{parent_id},
        kInstrument,
        Side::Buy,
        Quantity{quantity},
        limit,
        RoutingIntent::AggressiveIOC};
}

[[nodiscard]] risk::PayloadDigest digest(const std::uint8_t seed) noexcept {
    risk::PayloadDigest result{};
    for (std::size_t index = 0U; index < result.size(); ++index) {
        result[index] = static_cast<std::byte>(
            static_cast<std::uint8_t>(seed + index));
    }
    return result;
}

[[nodiscard]] risk::RiskCommand make_command(
    const std::uint64_t request_id = 101U,
    const std::uint64_t parent_id = 1U,
    const std::uint64_t quantity = 10U,
    const Price limit = Price{101}) noexcept {
    return risk::RiskCommand{
        risk::RiskCommandKind::NewOrder,
        request_id,
        digest(static_cast<std::uint8_t>(request_id)),
        kClient,
        kAccount,
        ParentOrderId{parent_id},
        kInstrument,
        Side::Buy,
        Quantity{quantity},
        limit};
}

[[nodiscard]] DispatchRequestMetadata metadata(
    const std::uint64_t sequence = 91U,
    const std::uint64_t decision_time = 1'050U) noexcept {
    return DispatchRequestMetadata{
        sequence, decision_time, decision_time + 10U, decision_time + 5U};
}

void put_u32(
    const std::span<std::byte> destination,
    const std::size_t offset,
    const std::uint32_t value) noexcept {
    destination[offset] = static_cast<std::byte>((value >> 24U) & 0xffU);
    destination[offset + 1U] =
        static_cast<std::byte>((value >> 16U) & 0xffU);
    destination[offset + 2U] =
        static_cast<std::byte>((value >> 8U) & 0xffU);
    destination[offset + 3U] = static_cast<std::byte>(value & 0xffU);
}

void put_u64(
    const std::span<std::byte> destination,
    const std::size_t offset,
    const std::uint64_t value) noexcept {
    for (std::size_t index = 0U; index < 8U; ++index) {
        const auto shift = static_cast<unsigned>((7U - index) * 8U);
        destination[offset + index] =
            static_cast<std::byte>((value >> shift) & 0xffU);
    }
}

class DeterministicEncoder final : public IChildFrameEncoder {
public:
    [[nodiscard]] FrameEncodeResult encode_new(
        const ParentOrder& order,
        const ChildAllocation& allocation,
        const PlannedChild& child,
        const std::span<std::byte> destination) noexcept override {
        constexpr std::size_t kBytes = 45U;
        if (fail) {
            return {FrameEncodeStatus::Failed, 0U};
        }
        if (destination.size() < kBytes || !order.id || !allocation.venue ||
            !child.child_order_id) {
            return {FrameEncodeStatus::InvalidInput, 0U};
        }
        destination[0] = std::byte{0x4eU};
        put_u32(destination, 1U, allocation.venue.value());
        put_u64(destination, 5U, order.id.value());
        put_u64(destination, 13U, child.child_order_id.value());
        put_u64(destination, 21U, child.dispatch_attempt_id);
        put_u64(destination, 29U, allocation.venue_quantity.units);
        put_u64(
            destination,
            37U,
            static_cast<std::uint64_t>(allocation.venue_limit_price.units));
        return {FrameEncodeStatus::Encoded,
                static_cast<std::uint16_t>(kBytes)};
    }

    bool fail{};
};

[[nodiscard]] EncodedFrame synthetic_frame(
    const std::uint64_t id,
    const std::byte marker = std::byte{0xeeU}) noexcept {
    EncodedFrame frame;
    frame.venue_id = kVenueOne.value();
    frame.child_id = id;
    frame.dispatch_attempt_id = id;
    frame.leadership_epoch = kLeadershipEpoch;
    frame.configuration_generation = kConfigurationGeneration;
    frame.venue_session_id = 1U;
    frame.venue_session_epoch = 1U;
    frame.ownership_generation = 1U;
    frame.dispatch_class = DispatchClass::NewOrReplace;
    frame.size = 1U;
    frame.storage[0] = marker;
    return frame;
}

void saturate(VenueTxQueues& queues) {
    constexpr std::uint64_t kFirst = 10'000U;
    const EncodedFrame filler = synthetic_frame(kFirst);
    for (std::uint64_t offset = 0U;
         offset < kNormalVenueQueueCapacity;
         ++offset) {
        static_cast<void>(offset);
        assert(queues.try_enqueue_normal(filler, 1U));
    }
    assert(queues.normal_available_approx() == 0U);
}

enum class RecorderFault : std::uint8_t {
    None,
    MutateRisk,
    MutateRoute,
    SaturateVenueOne,
    CorruptReturnedReceipt,
};

class FaultInjectingRecorder final : public recorder::ICommitLog {
public:
    FaultInjectingRecorder(
        recorder::InMemoryCommitLog& inner,
        risk::RiskKernel& risk_kernel,
        RouteKernel& route_kernel,
        VenueTxQueues& venue_one) noexcept
        : inner_(&inner),
          risk_kernel_(&risk_kernel),
          route_kernel_(&route_kernel),
          venue_one_(&venue_one) {}

    [[nodiscard]] recorder::CommitStatus try_commit_sync(
        const recorder::DurabilityLane lane,
        const std::uint64_t producer_sequence,
        const std::uint64_t leadership_epoch,
        const std::uint64_t configuration_generation,
        const std::span<const std::byte> intent_bytes,
        recorder::CommitReceipt& receipt) noexcept override {
        ++append_calls;
        const recorder::CommitStatus status = inner_->try_commit_sync(
            lane,
            producer_sequence,
            leadership_epoch,
            configuration_generation,
            intent_bytes,
            receipt);
        if (status == recorder::CommitStatus::Committed && !fault_fired) {
            fault_fired = true;
            switch (fault) {
                case RecorderFault::None:
                    break;
                case RecorderFault::MutateRisk:
                    mutation_succeeded = risk_kernel_->set_kill_switch(true);
                    break;
                case RecorderFault::MutateRoute:
                    mutation_succeeded = route_kernel_->set_kill_switch(true);
                    break;
                case RecorderFault::SaturateVenueOne:
                    saturate(*venue_one_);
                    mutation_succeeded = true;
                    break;
                case RecorderFault::CorruptReturnedReceipt:
                    receipt.payload_crc32c ^= 1U;
                    mutation_succeeded = true;
                    break;
            }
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

    [[nodiscard]] recorder::ReadStatus read_tca_batch(
        const recorder::CommitSeq seq,
        recorder::DurableBatch& batch,
        recorder::CommitReceipt& receipt) const noexcept override {
        return inner_->read_tca_batch(seq, batch, receipt);
    }

    [[nodiscard]] recorder::CommitLogMetadata metadata()
        const noexcept override {
        return inner_->metadata();
    }

    RecorderFault fault{RecorderFault::None};
    bool fault_fired{};
    bool mutation_succeeded{};
    std::uint64_t append_calls{};

private:
    recorder::InMemoryCommitLog* inner_{};
    risk::RiskKernel* risk_kernel_{};
    RouteKernel* route_kernel_{};
    VenueTxQueues* venue_one_{};
};

class MissingReceiptCommitLog final : public recorder::ICommitLog {
public:
    [[nodiscard]] recorder::CommitStatus try_commit_sync(
        recorder::DurabilityLane,
        std::uint64_t,
        std::uint64_t,
        std::uint64_t,
        std::span<const std::byte>,
        recorder::CommitReceipt& receipt) noexcept override {
        ++append_calls;
        receipt = {};
        return recorder::CommitStatus::Committed;
    }

    [[nodiscard]] recorder::CommitSeq durable_high_water()
        const noexcept override {
        return 0U;
    }

    [[nodiscard]] recorder::ReadStatus read_intent(
        recorder::CommitSeq,
        std::span<std::byte>,
        std::size_t&,
        recorder::CommitReceipt&) const noexcept override {
        return recorder::ReadStatus::InvalidCommitSeq;
    }

    [[nodiscard]] recorder::ReplayStatus replay(
        recorder::ReplayRange,
        recorder::ICommitReplaySink&) const noexcept override {
        return recorder::ReplayStatus::Empty;
    }

    [[nodiscard]] recorder::AcknowledgeStatus acknowledge(
        recorder::CommitSeq) noexcept override {
        return recorder::AcknowledgeStatus::InvalidCommitSeq;
    }

    [[nodiscard]] recorder::CommitLogMetadata metadata()
        const noexcept override {
        return {};
    }

    std::uint64_t append_calls{};
};

struct Fixture final {
    Fixture()
        : candidates(candidate_table()),
          route_configuration(make_route_configuration()),
          route_kernel(
              route_configuration,
              *candidates,
              WireIdentityMode::ReferenceGeneric),
          accounts(account_configuration()),
          clients(client_configuration()),
          risk_kernel(route_kernel.configure_account_risk(
              make_risk_configuration(), accounts, clients, restricted)),
          tier0({64U, 4U, 4U, true}),
          recorder(tier0, risk_kernel, route_kernel, venue_one),
          pipeline(
              route_kernel,
              recorder,
              registry,
              {kLeadershipEpoch, kConfigurationGeneration}) {
        assert(registry.register_venue(kVenueOne, venue_one, encoder_one) ==
               VenueRegistrationStatus::Registered);
        assert(registry.register_venue(kVenueTwo, venue_two, encoder_two) ==
               VenueRegistrationStatus::Registered);
        assert(registry.seal());
    }

    std::shared_ptr<const CandidateTable> candidates;
    CoreConfiguration route_configuration;
    RouteKernel route_kernel;
    std::array<risk::AccountRiskConfig, 1U> accounts;
    std::array<risk::ClientRiskConfig, 1U> clients;
    std::array<InstrumentId, 0U> restricted{};
    risk::RiskKernel& risk_kernel;
    recorder::InMemoryCommitLog tier0;
    VenueTxQueues venue_one;
    VenueTxQueues venue_two;
    DeterministicEncoder encoder_one;
    DeterministicEncoder encoder_two;
    FixedVenueRegistry registry;
    FaultInjectingRecorder recorder;
    DispatchPipeline pipeline;
};

class CanonicalReader final {
public:
    explicit CanonicalReader(const std::span<const std::byte> bytes) noexcept
        : bytes_(bytes) {}

    [[nodiscard]] bool read_u8(std::uint8_t& output) noexcept {
        if (remaining() < 1U) {
            return false;
        }
        output = std::to_integer<std::uint8_t>(bytes_[offset_++]);
        return true;
    }

    [[nodiscard]] bool read_u16(std::uint16_t& output) noexcept {
        if (remaining() < 2U) {
            return false;
        }
        output = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(
                 std::to_integer<std::uint8_t>(bytes_[offset_])) << 8U) |
            std::to_integer<std::uint8_t>(bytes_[offset_ + 1U]));
        offset_ += 2U;
        return true;
    }

    [[nodiscard]] bool read_u32(std::uint32_t& output) noexcept {
        if (remaining() < 4U) {
            return false;
        }
        output = 0U;
        for (std::size_t index = 0U; index < 4U; ++index) {
            output = (output << 8U) |
                std::to_integer<std::uint8_t>(bytes_[offset_ + index]);
        }
        offset_ += 4U;
        return true;
    }

    [[nodiscard]] bool read_u64(std::uint64_t& output) noexcept {
        if (remaining() < 8U) {
            return false;
        }
        output = 0U;
        for (std::size_t index = 0U; index < 8U; ++index) {
            output = (output << 8U) |
                std::to_integer<std::uint8_t>(bytes_[offset_ + index]);
        }
        offset_ += 8U;
        return true;
    }

    [[nodiscard]] bool read_i64(std::int64_t& output) noexcept {
        std::uint64_t value{};
        if (!read_u64(value)) {
            return false;
        }
        output = static_cast<std::int64_t>(value);
        return true;
    }

    [[nodiscard]] bool skip(const std::size_t count) noexcept {
        if (remaining() < count) {
            return false;
        }
        offset_ += count;
        return true;
    }

    [[nodiscard]] bool read_bytes(
        const std::size_t count,
        std::span<const std::byte>& output) noexcept {
        if (remaining() < count) {
            return false;
        }
        output = bytes_.subspan(offset_, count);
        offset_ += count;
        return true;
    }

    [[nodiscard]] std::size_t remaining() const noexcept {
        return bytes_.size() - offset_;
    }

private:
    std::span<const std::byte> bytes_;
    std::size_t offset_{};
};

struct RecordedFrames final {
    std::uint16_t count{};
    std::array<std::array<std::byte, kMaximumEncodedFrameBytes>, 2U> bytes{};
    std::array<std::uint16_t, 2U> sizes{};
};

struct RecordedRiskReservation final {
    risk::RiskDelta full_delta;
    std::uint64_t metadata_risk_generation{};
    std::uint64_t metadata_configuration_generation{};
    std::uint64_t metadata_state_generation{};
    std::uint64_t metadata_last_commit_time_ns{};
    risk::ScopeRiskCounters client_before{};
    risk::ScopeRiskCounters client_full{};
    risk::ScopeRiskCounters account_before{};
    risk::ScopeRiskCounters account_full{};
    bool release_required{};
    ParentOrderId release_parent{};
    Quantity unrouted_remainder{};
    Notional release_notional{};
    RemainderAccountingStatus expected_remainder_status{
        RemainderAccountingStatus::NotRequired};
    std::uint64_t full_state_generation{};
    std::uint64_t final_state_generation{};
    risk::ScopeRiskCounters client_final{};
    risk::ScopeRiskCounters account_final{};
};

[[nodiscard]] bool read_risk_command(
    CanonicalReader& reader,
    risk::RiskCommand& output) noexcept {
    std::uint8_t kind{};
    std::span<const std::byte> payload_digest;
    std::uint32_t instrument{};
    std::uint8_t side{};
    std::uint64_t parent{};
    if (!reader.read_u8(kind) || !reader.read_u64(output.request_id) ||
        !reader.read_bytes(output.payload_digest.size(), payload_digest) ||
        !reader.read_u64(output.client_id) ||
        !reader.read_u64(output.account_id) || !reader.read_u64(parent) ||
        !reader.read_u32(instrument) || !reader.read_u8(side) ||
        !reader.read_u64(output.quantity.units) ||
        !reader.read_i64(output.limit_price.units)) {
        return false;
    }
    std::copy(
        payload_digest.begin(), payload_digest.end(), output.payload_digest.begin());
    output.kind = static_cast<risk::RiskCommandKind>(kind);
    output.parent_order_id = ParentOrderId{parent};
    output.instrument = InstrumentId{instrument};
    output.side = static_cast<Side>(side);
    return true;
}

[[nodiscard]] bool read_scope_counters(
    CanonicalReader& reader,
    risk::ScopeRiskCounters& output) noexcept {
    std::uint8_t found{};
    if (!reader.read_u8(found) ||
        !reader.read_u64(output.open_quantity.units) ||
        !reader.read_u64(output.open_notional.units) ||
        !reader.read_u32(output.open_orders) ||
        !reader.read_u32(output.normal_tokens) ||
        !reader.read_u32(output.cancel_tokens)) {
        return false;
    }
    output.found = found != 0U;
    return found <= 1U;
}

[[nodiscard]] RecordedRiskReservation decode_recorded_risk(
    const recorder::DurableRecordView record) {
    RecordedRiskReservation output;
    CanonicalReader reader(record.payload);
    std::uint8_t disposition{};
    std::uint8_t verdict{};
    std::uint8_t release_required{};
    std::uint8_t expected_status{};
    std::uint64_t release_parent{};
    assert(reader.read_u8(disposition));
    assert(reader.read_u8(verdict));
    output.full_delta.disposition =
        static_cast<risk::RiskPlanDisposition>(disposition);
    output.full_delta.verdict = static_cast<risk::RiskVerdict>(verdict);
    assert(read_risk_command(reader, output.full_delta.command));
    assert(reader.read_u64(output.full_delta.command_fingerprint));
    assert(reader.read_u64(output.full_delta.risk_generation));
    assert(reader.read_u64(output.full_delta.configuration_generation));
    assert(reader.read_u64(output.full_delta.kernel_state_generation));
    assert(reader.read_u64(output.full_delta.monotonic_time_ns));
    assert(reader.read_u64(output.full_delta.reservation_quantity.units));
    assert(reader.read_u64(output.full_delta.reservation_notional.units));
    assert(reader.read_u32(output.full_delta.normal_tokens_after));
    assert(reader.read_u32(output.full_delta.cancel_tokens_after));
    assert(reader.read_u64(output.full_delta.normal_refill_time_after));
    assert(reader.read_u64(output.full_delta.cancel_refill_time_after));
    assert(reader.read_u64(output.full_delta.authentication_tag));
    assert(reader.read_u64(output.metadata_risk_generation));
    assert(reader.read_u64(output.metadata_configuration_generation));
    assert(reader.read_u64(output.metadata_state_generation));
    assert(reader.read_u64(output.metadata_last_commit_time_ns));
    assert(read_scope_counters(reader, output.client_before));
    assert(read_scope_counters(reader, output.client_full));
    assert(read_scope_counters(reader, output.account_before));
    assert(read_scope_counters(reader, output.account_full));
    assert(reader.read_u8(release_required));
    assert(reader.read_u64(release_parent));
    assert(reader.read_u64(output.unrouted_remainder.units));
    assert(reader.read_u64(output.release_notional.units));
    assert(reader.read_u8(expected_status));
    assert(reader.read_u64(output.full_state_generation));
    assert(reader.read_u64(output.final_state_generation));
    assert(read_scope_counters(reader, output.client_final));
    assert(read_scope_counters(reader, output.account_final));
    assert(reader.remaining() == 0U);
    assert(release_required <= 1U);
    output.release_required = release_required != 0U;
    output.release_parent = ParentOrderId{release_parent};
    output.expected_remainder_status =
        static_cast<RemainderAccountingStatus>(expected_status);
    return output;
}

[[nodiscard]] RecordedFrames decode_recorded_frames(
    const recorder::DurableRecordView record) {
    RecordedFrames output;
    CanonicalReader reader(record.payload);
    assert(reader.read_u16(output.count));
    assert(output.count == 2U);
    for (std::size_t index = 0U; index < output.count; ++index) {
        assert(reader.skip(4U + 8U + 8U + 8U + 8U + 1U));
        std::uint8_t wire_size{};
        assert(reader.read_u8(wire_size));
        assert(reader.skip(wire_size));
        assert(reader.read_u16(output.sizes[index]));
        std::span<const std::byte> frame_bytes;
        assert(reader.read_bytes(output.sizes[index], frame_bytes));
        assert(output.sizes[index] <= output.bytes[index].size());
        std::copy(
            frame_bytes.begin(), frame_bytes.end(), output.bytes[index].begin());
    }
    std::uint16_t ownership_count{};
    assert(reader.read_u16(ownership_count));
    assert(ownership_count == output.count);
    for (std::size_t index{}; index < ownership_count; ++index) {
        std::uint32_t venue{};
        std::uint64_t child{};
        std::uint64_t venue_session_id{};
        std::uint64_t venue_session_epoch{};
        std::uint64_t ownership_generation{};
        std::uint64_t last_dispatch_attempt_id{};
        std::uint8_t wire_size{};
        assert(reader.read_u32(venue));
        assert(reader.read_u64(child));
        assert(reader.read_u64(venue_session_id));
        assert(reader.read_u64(venue_session_epoch));
        assert(reader.read_u64(ownership_generation));
        assert(reader.read_u64(last_dispatch_attempt_id));
        assert(reader.read_u8(wire_size));
        assert(venue != 0U && child != 0U && venue_session_id != 0U &&
               venue_session_epoch != 0U && ownership_generation != 0U &&
               last_dispatch_attempt_id != 0U && wire_size != 0U &&
               wire_size <= dataplane::kInlineWireIdentityBytes);
        assert(reader.skip(wire_size));
    }
    assert(reader.remaining() == 0U);
    return output;
}

void assert_no_committed_state(const Fixture& fixture) {
    assert(fixture.risk_kernel.metadata().active_parents == 0U);
    assert(fixture.route_kernel.active_parent_count() == 0U);
    assert(fixture.venue_one.normal_size_approx() == 0U);
    assert(fixture.venue_two.normal_size_approx() == 0U);
}

[[nodiscard]] RecordedRiskReservation recorded_risk_reservation(
    Fixture& fixture,
    const DispatchPipelineResult& result) {
    recorder::DurableBatch batch;
    recorder::CommitReceipt receipt;
    assert(fixture.tier0.read_tca_batch(
               result.receipt.commit_seq, batch, receipt) ==
           recorder::ReadStatus::Ok);
    const auto record = batch.record(1U);
    assert(record.has_value());
    assert(record->type == static_cast<std::uint16_t>(
                               DispatchRecordType::AccountClientRiskDelta));
    assert(record->version == kDispatchRecordVersion);
    return decode_recorded_risk(*record);
}

void assert_scope(
    const risk::ScopeRiskCounters& actual,
    const Quantity quantity,
    const Notional notional,
    const std::uint32_t open_orders) {
    assert(actual.found);
    assert(actual.open_quantity == quantity);
    assert(actual.open_notional == notional);
    assert(actual.open_orders == open_orders);
}

void assert_batch_is_complete(
    Fixture& fixture,
    const DispatchPipelineResult& result,
    RecordedFrames& recorded) {
    assert(result.committed_intent_bytes == kTwoChildDispatchIntentBytes);
    assert(result.committed_intent_bytes <=
           recorder::kHotPathCommitIntentMaxBytes);
    recorder::DurableBatch batch;
    recorder::CommitReceipt receipt;
    assert(fixture.tier0.read_tca_batch(
               result.receipt.commit_seq, batch, receipt) ==
           recorder::ReadStatus::Ok);
    assert(batch.record_count() == 5U);
    const std::array expected_types{
        DispatchRecordType::ClientAccountCommand,
        DispatchRecordType::AccountClientRiskDelta,
        DispatchRecordType::PinnedRouteInputs,
        DispatchRecordType::RouteDecision,
        DispatchRecordType::ExactChildFrames};
    for (std::size_t index = 0U; index < expected_types.size(); ++index) {
        const auto record = batch.record(index);
        assert(record.has_value());
        assert(record->type == static_cast<std::uint16_t>(expected_types[index]));
        assert(record->version == kDispatchRecordVersion);
        assert(!record->payload.empty());
    }
    assert(batch.record(0U)->type >= 0x1201U);
    assert(batch.record(0U)->type != 0x1101U);
    assert(batch.record(1U)->payload.size() > 250U);
    assert(batch.record(2U)->payload.size() > 150U);
    assert(batch.record(3U)->payload.size() > 150U);
    recorded = decode_recorded_frames(*batch.record(4U));
    assert(recorded.sizes[0U] == 45U);
    assert(recorded.sizes[1U] == 45U);
    assert(recorded.bytes[0U][0U] == std::byte{0x4eU});
    assert(recorded.bytes[1U][0U] == std::byte{0x4eU});
    assert(receipt == result.receipt);
    const recorder::DispatchAuthorization expected_authorization{1U, 1U, 2U};
    assert(batch.dispatch_authorization() == expected_authorization);
}

void test_owner_checkpoint_restores_account_and_client() {
    auto active = std::make_unique<Fixture>();
    const auto command = make_command();
    const auto result = active->pipeline.try_dispatch(command, make_parent(), live_views(), metadata());
    assert(result.dispatched());
    const auto image = active->route_kernel.save_state();
    assert(image.size() <= active->route_kernel.maximum_saved_state_size());
    std::vector<std::byte> destination{std::byte{0x73}};
    destination.reserve(1 + image.size());
    {
        allocation_probe::Scope probe;
        active->route_kernel.save_state_into(destination);
        assert(probe.allocations() == 0);
    }
    assert(destination.front() == std::byte{0x73});
    assert(std::equal(image.begin(), image.end(), destination.begin() + 1, destination.end()));
    const auto saved_size = destination.size();
    bool rejected{};
    try {
        active->route_kernel.save_state_into(destination);
    } catch (const std::length_error&) { rejected = true; }
    assert(rejected && destination.size() == saved_size);
    auto restarted = std::make_unique<Fixture>();
    restarted->route_kernel.restore_state(image);
    const auto before = active->risk_kernel.account_counters(kAccount);
    const auto after = restarted->risk_kernel.account_counters(kAccount);
    assert(before.open_quantity && before.open_quantity == after.open_quantity);
    assert(before.open_notional == after.open_notional && before.open_orders == after.open_orders);
    assert(restarted->risk_kernel.client_counters(kClient).open_quantity == after.open_quantity);
    assert(restarted->route_kernel.instrument_counters(kInstrument).gross_outstanding == after.open_quantity);
    assert(restarted->risk_kernel.plan(command, metadata().decision_time_ns).disposition ==
           risk::RiskPlanDisposition::DuplicateReplay);
    const auto child = restarted->route_kernel.inspect().children.front();
    adapters::NormalizedExecutionReport fill{};
    fill.venue = child.venue;
    fill.session_epoch = child.session_epoch;
    fill.wire_order_id = child.wire_order_id;
    fill.execution_id = "after-restart-fill";
    fill.kind = adapters::ExecutionKind::Trade;
    fill.status = adapters::NormalizedOrderStatus::PartiallyFilled;
    fill.cumulative_quantity = Quantity{1};
    fill.last_quantity = Quantity{1};
    fill.last_price = child.limit_price;
    fill.leaves_quantity = Quantity{child.ordered.units - 1U};
    assert(restarted->route_kernel.execution(fill).status == LiveStatus::Applied);
    assert(restarted->risk_kernel.client_counters(kClient).open_quantity.units == before.open_quantity.units - 1);
    assert(restarted->risk_kernel.account_counters(kAccount).open_quantity ==
           restarted->route_kernel.instrument_counters(kInstrument).gross_outstanding);
    {
        allocation_probe::Scope probe;
        restarted->route_kernel.restore_committed_state(image);
        assert(probe.allocations() == 0);
    }
    assert(restarted->route_kernel.save_state() == image);
    assert(restarted->risk_kernel.account_counters(kAccount).open_quantity == before.open_quantity);
    assert(restarted->risk_kernel.client_counters(kClient).open_notional == before.open_notional);
    assert(restarted->route_kernel.execution(fill).status == LiveStatus::Applied);
    assert(restarted->route_kernel.execution(fill).status == LiveStatus::Duplicate);
}

void test_success_one_append_exact_frames_and_conservation() {
    Fixture fixture;
    const auto views = live_views();
    const risk::RiskCommand command = make_command();
    const ParentOrder parent = make_parent();
    DispatchPipelineResult result;
    {
        allocation_probe::Scope probe;
        result = fixture.pipeline.try_dispatch(
            command, parent, views, metadata());
        assert(probe.allocations() == 0U);
    }

    assert(result.dispatched());
    assert(result.child_count == 2U);
    assert(result.unrouted_remainder == Quantity{});
    assert(result.remainder_accounting_status ==
           RemainderAccountingStatus::NotRequired);
    assert(fixture.recorder.append_calls == 1U);
    assert(!fixture.pipeline.fail_stopped());
    assert(fixture.risk_kernel.client_counters(kClient).open_quantity ==
           Quantity{10U});
    assert(fixture.risk_kernel.client_counters(kClient).open_notional ==
           Notional{1'010U});
    assert(fixture.risk_kernel.account_counters(kAccount).open_orders == 1U);
    assert(fixture.route_kernel.instrument_counters(kInstrument)
               .gross_outstanding == Quantity{10U});
    assert(fixture.route_kernel.instrument_counters(kInstrument).open_parents ==
           1U);
    assert(fixture.route_kernel.instrument_counters(kInstrument).open_children ==
           2U);

    RecordedFrames recorded;
    assert_batch_is_complete(fixture, result, recorded);
    const RecordedRiskReservation reservation =
        recorded_risk_reservation(fixture, result);
    assert(!reservation.release_required);
    assert(reservation.release_parent == parent.id);
    assert(reservation.unrouted_remainder == Quantity{});
    assert(reservation.release_notional == Notional{});
    assert(reservation.expected_remainder_status ==
           RemainderAccountingStatus::NotRequired);
    assert(reservation.full_state_generation ==
           reservation.metadata_state_generation + 1U);
    assert(reservation.final_state_generation ==
           reservation.full_state_generation);
    assert_scope(reservation.client_full, Quantity{10U}, Notional{1'010U}, 1U);
    assert_scope(reservation.client_final, Quantity{10U}, Notional{1'010U}, 1U);
    assert_scope(reservation.account_full, Quantity{10U}, Notional{1'010U}, 1U);
    assert_scope(reservation.account_final, Quantity{10U}, Notional{1'010U}, 1U);

    AuthorizedFrame queued_one;
    AuthorizedFrame queued_two;
    assert(fixture.venue_one.try_pop_normal(queued_one));
    assert(fixture.venue_two.try_pop_normal(queued_two));
    assert(queued_one.frame.size == recorded.sizes[0U]);
    assert(queued_two.frame.size == recorded.sizes[1U]);
    assert(std::equal(
        queued_one.frame.bytes().begin(),
        queued_one.frame.bytes().end(),
        recorded.bytes[0U].begin()));
    assert(std::equal(
        queued_two.frame.bytes().begin(),
        queued_two.frame.bytes().end(),
        recorded.bytes[1U].begin()));

    assert(fixture.route_kernel.release_child(parent.id, kVenueOne) ==
           ReleaseStatus::Released);
    assert(fixture.route_kernel.release_child(parent.id, kVenueTwo) ==
           ReleaseStatus::Released);
    assert(!fixture.risk_kernel.active_parent(parent.id).found);
    assert(fixture.route_kernel.active_parent_count() == 0U);
    assert(fixture.route_kernel.instrument_counters(kInstrument)
               .gross_outstanding == Quantity{});
    assert(fixture.route_kernel.instrument_counters(kInstrument).open_parents ==
           0U);
    assert(fixture.route_kernel.instrument_counters(kInstrument).open_children ==
           0U);
    assert(fixture.risk_kernel.client_counters(kClient).open_quantity ==
           Quantity{});
    assert(fixture.risk_kernel.client_counters(kClient).open_notional ==
           Notional{});
    assert(fixture.risk_kernel.client_counters(kClient).open_orders == 0U);
    assert(fixture.risk_kernel.account_counters(kAccount).open_quantity ==
           Quantity{});
    assert(fixture.risk_kernel.account_counters(kAccount).open_notional ==
           Notional{});
    assert(fixture.risk_kernel.account_counters(kAccount).open_orders == 0U);
}

void test_partial_ioc_releases_unrouted_risk_and_replays_exact_durable_bytes() {
    Fixture fixture;
    const auto views = live_views();
    const risk::RiskCommand command = make_command(101U, 1U, 12U);
    const ParentOrder parent = make_parent(1U, 12U);
    DispatchPipelineResult result;
    {
        allocation_probe::Scope probe;
        result = fixture.pipeline.try_dispatch(
            command, parent, views, metadata());
        assert(probe.allocations() == 0U);
    }

    assert(result.dispatched());
    assert(result.child_count == 2U);
    assert(result.unrouted_remainder == Quantity{2U});
    assert(result.remainder_accounting_status ==
           RemainderAccountingStatus::Applied);
    assert(fixture.recorder.append_calls == 1U);
    assert(fixture.risk_kernel.metadata().active_parents == 1U);
    assert_scope(
        fixture.risk_kernel.client_counters(kClient),
        Quantity{10U},
        Notional{1'010U},
        1U);
    assert_scope(
        fixture.risk_kernel.account_counters(kAccount),
        Quantity{10U},
        Notional{1'010U},
        1U);
    assert(fixture.risk_kernel.active_parent(parent.id).remaining_quantity ==
           Quantity{10U});
    assert(fixture.route_kernel.instrument_counters(kInstrument)
               .gross_outstanding == Quantity{10U});

    const RecordedRiskReservation reservation =
        recorded_risk_reservation(fixture, result);
    assert(reservation.full_delta.committable());
    assert(reservation.full_delta.command.parent_order_id == parent.id);
    assert(reservation.full_delta.reservation_quantity == Quantity{12U});
    assert(reservation.full_delta.reservation_notional == Notional{1'212U});
    assert(reservation.release_required);
    assert(reservation.release_parent == parent.id);
    assert(reservation.unrouted_remainder == Quantity{2U});
    assert(reservation.release_notional == Notional{202U});
    assert(reservation.expected_remainder_status ==
           RemainderAccountingStatus::Applied);
    assert(reservation.full_state_generation ==
           reservation.full_delta.kernel_state_generation + 1U);
    assert(reservation.final_state_generation ==
           reservation.full_state_generation + 1U);
    assert_scope(reservation.client_before, Quantity{}, Notional{}, 0U);
    assert_scope(reservation.client_full, Quantity{12U}, Notional{1'212U}, 1U);
    assert_scope(reservation.client_final, Quantity{10U}, Notional{1'010U}, 1U);
    assert_scope(reservation.account_before, Quantity{}, Notional{}, 0U);
    assert_scope(reservation.account_full, Quantity{12U}, Notional{1'212U}, 1U);
    assert_scope(reservation.account_final, Quantity{10U}, Notional{1'010U}, 1U);

    const auto recovered_accounts = account_configuration();
    const auto recovered_clients = client_configuration();
    const std::array<InstrumentId, 0U> recovered_restricted{};
    risk::RiskKernel recovered(
        make_risk_configuration(),
        recovered_accounts,
        recovered_clients,
        recovered_restricted);
    assert(recovered.begin_recovery());
    assert(recovered.restore_recovered_delta(reservation.full_delta) ==
           risk::RiskRecoveryImportStatus::Imported);
    assert(recovered.apply_recovered_release(
               reservation.release_parent, reservation.unrouted_remainder) ==
           risk::RiskAccountingStatus::Applied);
    assert_scope(
        recovered.client_counters(kClient),
        Quantity{10U},
        Notional{1'010U},
        1U);
    assert_scope(
        recovered.account_counters(kAccount),
        Quantity{10U},
        Notional{1'010U},
        1U);
    assert(recovered.metadata().kernel_state_generation ==
           reservation.final_state_generation);
    assert(recovered.complete_recovery());

    assert(fixture.route_kernel.release_child(parent.id, kVenueOne) ==
           ReleaseStatus::Released);
    assert(fixture.route_kernel.release_child(parent.id, kVenueTwo) ==
           ReleaseStatus::Released);
    assert(fixture.route_kernel.active_parent_count() == 0U);
    assert(fixture.route_kernel.instrument_counters(kInstrument)
               .gross_outstanding == Quantity{});
    assert_scope(
        fixture.risk_kernel.client_counters(kClient),
        Quantity{},
        Notional{},
        0U);
    assert_scope(
        fixture.risk_kernel.account_counters(kAccount),
        Quantity{},
        Notional{},
        0U);
    assert(fixture.risk_kernel.metadata().active_parents == 0U);
}

void restore_risk_state_generation(
    Fixture& fixture,
    const std::uint64_t state_generation) {
    std::array<risk::RecoveredAccountRiskState, 1U> accounts{};
    std::array<risk::RecoveredClientRiskState, 1U> clients{};
    std::array<risk::RecoveredParentRiskState, 4U> parents{};
    std::array<risk::RecoveredDedupeRiskState, 4U> dedupe{};
    const risk::RiskRecoveryExportResult exported =
        fixture.risk_kernel.export_recovery_snapshot(
            accounts, clients, parents, dedupe);
    assert(exported.exported());
    risk::RiskRecoveryKernelState state =
        fixture.risk_kernel.recovery_kernel_state();
    state.kernel_state_generation = state_generation;
    assert(fixture.risk_kernel.begin_recovery());
    assert(fixture.risk_kernel.import_recovery_snapshot(
               state,
               std::span{accounts}.first(exported.account_count),
               std::span{clients}.first(exported.client_count),
               std::span{parents}.first(exported.active_parent_count),
               std::span{dedupe}.first(exported.dedupe_count)) ==
           risk::RiskRecoveryImportStatus::Imported);
    assert(fixture.risk_kernel.complete_recovery());
}

void test_partial_ioc_generation_exhaustion_is_rejected_before_durability() {
    Fixture fixture;
    restore_risk_state_generation(
        fixture, std::numeric_limits<std::uint64_t>::max() - 1U);
    const auto views = live_views();
    const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
        make_command(101U, 1U, 12U),
        make_parent(1U, 12U),
        views,
        metadata());
    assert(result.status ==
           DispatchPipelineStatus::RemainderAccountingPreflightRejected);
    assert(result.unrouted_remainder == Quantity{2U});
    assert(result.remainder_accounting_status ==
           RemainderAccountingStatus::GenerationExhausted);
    assert(fixture.recorder.append_calls == 0U);
    assert(fixture.risk_kernel.metadata().kernel_state_generation ==
           std::numeric_limits<std::uint64_t>::max() - 1U);
    assert_no_committed_state(fixture);
}

void test_duplicate_conflict_and_loop_reject_before_append() {
    Fixture fixture;
    const auto views = live_views();
    const risk::RiskCommand command = make_command();
    const ParentOrder parent = make_parent();
    const DispatchPipelineResult first = fixture.pipeline.try_dispatch(
        command, parent, views, metadata());
    assert(first.dispatched());
    assert(fixture.recorder.append_calls == 1U);

    const DispatchPipelineResult replay = fixture.pipeline.try_dispatch(
        command, parent, views, metadata(92U, 1'060U));
    assert(replay.status == DispatchPipelineStatus::RiskDuplicateReplay);
    assert(fixture.recorder.append_calls == 1U);

    risk::RiskCommand conflict = command;
    conflict.payload_digest[0U] ^= std::byte{0xffU};
    const DispatchPipelineResult conflict_result = fixture.pipeline.try_dispatch(
        conflict, parent, views, metadata(93U, 1'070U));
    assert(conflict_result.status == DispatchPipelineStatus::RiskDuplicateConflict);
    assert(fixture.recorder.append_calls == 1U);

    const risk::RiskCommand loop = make_command(102U);
    const DispatchPipelineResult loop_result = fixture.pipeline.try_dispatch(
        loop, parent, views, metadata(94U, 1'080U));
    assert(loop_result.status == DispatchPipelineStatus::RiskRejected);
    assert(loop_result.risk_verdict == risk::RiskVerdict::DuplicateParent);
    assert(fixture.recorder.append_calls == 1U);
    assert(fixture.route_kernel.active_parent_count() == 1U);
    assert(fixture.venue_one.normal_size_approx() == 1U);
    assert(fixture.venue_two.normal_size_approx() == 1U);
}

void test_all_preappend_failures_leave_both_kernels_unchanged() {
    const auto views = live_views();
    {
        Fixture fixture;
        const ParentOrder too_large = make_parent(1U, 101U);
        const risk::RiskCommand command = make_command(101U, 1U, 101U);
        const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
            command, too_large, views, metadata());
        assert(result.status == DispatchPipelineStatus::RiskRejected);
        assert(result.risk_verdict == risk::RiskVerdict::OrderQuantityExceeded);
        assert(fixture.recorder.append_calls == 0U);
        assert_no_committed_state(fixture);
    }
    {
        Fixture fixture;
        const ParentOrder no_price = make_parent(1U, 10U, Price{99});
        const risk::RiskCommand command =
            make_command(101U, 1U, 10U, Price{99});
        const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
            command, no_price, views, metadata());
        assert(result.status == DispatchPipelineStatus::RouteRejected);
        assert(fixture.recorder.append_calls == 0U);
        assert_no_committed_state(fixture);
        assert(fixture.risk_kernel.metadata().dedupe_entries == 0U);
    }
    {
        Fixture fixture;
        saturate(fixture.venue_one);
        const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
            make_command(), make_parent(), views, metadata());
        assert(result.status ==
               DispatchPipelineStatus::NormalQueueCapacityUnavailable);
        assert(fixture.recorder.append_calls == 0U);
        assert(fixture.risk_kernel.metadata().active_parents == 0U);
        assert(fixture.route_kernel.active_parent_count() == 0U);
        assert(fixture.venue_two.normal_size_approx() == 0U);
    }
    {
        Fixture fixture;
        fixture.encoder_one.fail = true;
        const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
            make_command(), make_parent(), views, metadata());
        assert(result.status == DispatchPipelineStatus::FrameEncodingFailed);
        assert(result.encode_status == FrameEncodeStatus::Failed);
        assert(fixture.recorder.append_calls == 0U);
        assert_no_committed_state(fixture);
    }
}

void assert_recovery_batch_readable(
    Fixture& fixture,
    const DispatchPipelineResult& result) {
    assert(result.recovery.required);
    assert(result.recovery.durable_locator_complete);
    assert(result.recovery.commit_seq == result.receipt.commit_seq);
    assert(result.recovery.producer_sequence ==
           result.receipt.producer_sequence);
    assert(result.recovery.record_hash == result.receipt.record_hash);
    recorder::DurableBatch batch;
    recorder::CommitReceipt receipt;
    assert(fixture.tier0.read_tca_batch(
               result.recovery.commit_seq, batch, receipt) ==
           recorder::ReadStatus::Ok);
    assert(batch.record_count() == 5U);
    assert(receipt == result.receipt);
}

void test_posttoken_risk_commit_mismatch_is_durable_only_failstop() {
    Fixture fixture;
    fixture.recorder.fault = RecorderFault::MutateRisk;
    const auto views = live_views();
    const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata());
    assert(fixture.recorder.mutation_succeeded);
    assert(result.status == DispatchPipelineStatus::RiskCommitRejectedFailStop);
    assert(result.risk_commit_status == risk::RiskCommitStatus::StaleDelta);
    assert(result.recovery.applied_phase == RecoveryCommitPhase::DurableOnly);
    assert(fixture.pipeline.fail_stopped());
    assert_recovery_batch_readable(fixture, result);
    assert_no_committed_state(fixture);

    const DispatchPipelineResult stopped = fixture.pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata(92U, 1'060U));
    assert(stopped.status == DispatchPipelineStatus::FailStopped);
    assert(stopped.recovery.required);
    assert(fixture.recorder.append_calls == 1U);
}

void test_posttoken_route_commit_mismatch_reports_risk_committed() {
    Fixture fixture;
    fixture.recorder.fault = RecorderFault::MutateRoute;
    const auto views = live_views();
    const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata());
    assert(fixture.recorder.mutation_succeeded);
    assert(result.status == DispatchPipelineStatus::RouteCommitRejectedFailStop);
    assert(result.risk_commit_status == risk::RiskCommitStatus::Committed);
    assert(result.route_commit_status == CommitStatus::StalePlan);
    assert(result.recovery.applied_phase == RecoveryCommitPhase::RiskCommitted);
    assert(fixture.pipeline.fail_stopped());
    assert_recovery_batch_readable(fixture, result);
    assert(fixture.risk_kernel.metadata().active_parents == 1U);
    assert(fixture.risk_kernel.client_counters(kClient).open_quantity ==
           Quantity{10U});
    assert(fixture.route_kernel.active_parent_count() == 0U);
    assert(fixture.venue_one.normal_size_approx() == 0U);
    assert(fixture.venue_two.normal_size_approx() == 0U);
    assert(fixture.risk_kernel.terminal(ParentOrderId{1U}) ==
           risk::RiskAccountingStatus::Applied);
}

void test_partial_route_commit_mismatch_reports_remainder_released() {
    Fixture fixture;
    fixture.recorder.fault = RecorderFault::MutateRoute;
    const auto views = live_views();
    const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
        make_command(101U, 1U, 12U),
        make_parent(1U, 12U),
        views,
        metadata());
    assert(fixture.recorder.mutation_succeeded);
    assert(result.status == DispatchPipelineStatus::RouteCommitRejectedFailStop);
    assert(result.risk_commit_status == risk::RiskCommitStatus::Committed);
    assert(result.route_commit_status == CommitStatus::StalePlan);
    assert(result.unrouted_remainder == Quantity{2U});
    assert(result.remainder_accounting_status ==
           RemainderAccountingStatus::Applied);
    assert(result.recovery.applied_phase ==
           RecoveryCommitPhase::RiskAndRemainderReleased);
    assert(result.recovery.unrouted_remainder == Quantity{2U});
    assert(result.recovery.remainder_accounting_status ==
           RemainderAccountingStatus::Applied);
    assert(fixture.pipeline.fail_stopped());
    assert_recovery_batch_readable(fixture, result);
    assert_scope(
        fixture.risk_kernel.client_counters(kClient),
        Quantity{10U},
        Notional{1'010U},
        1U);
    assert(fixture.risk_kernel.active_parent(ParentOrderId{1U})
               .remaining_quantity == Quantity{10U});
    assert(fixture.route_kernel.active_parent_count() == 0U);
    assert(fixture.venue_one.normal_size_approx() == 0U);
    assert(fixture.venue_two.normal_size_approx() == 0U);
    assert(fixture.risk_kernel.terminal(ParentOrderId{1U}) ==
           risk::RiskAccountingStatus::Applied);
}

void test_queue_ownership_violation_latches_both_commits() {
    Fixture fixture;
    fixture.recorder.fault = RecorderFault::SaturateVenueOne;
    const auto views = live_views();
    const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata());
    assert(fixture.recorder.mutation_succeeded);
    assert(result.status ==
           DispatchPipelineStatus::QueueOwnershipInvariantFailStop);
    assert(result.recovery.required);
    assert(result.recovery.applied_phase ==
           RecoveryCommitPhase::RiskAndRouteCommitted);
    assert(fixture.pipeline.fail_stopped());
    assert(fixture.risk_kernel.metadata().active_parents == 1U);
    assert(fixture.route_kernel.active_parent_count() == 1U);
    assert(fixture.venue_one.normal_size_approx() ==
           kNormalVenueQueueCapacity);
    assert(fixture.venue_two.normal_size_approx() == 0U);
    assert_recovery_batch_readable(fixture, result);
}

void test_missing_receipt_is_explicit_incomplete_locator_failstop() {
    const auto candidates = candidate_table();
    const CoreConfiguration route_configuration = make_route_configuration();
    RouteKernel route_kernel(
        route_configuration,
        *candidates,
        WireIdentityMode::ReferenceGeneric);
    const auto accounts = account_configuration();
    const auto clients = client_configuration();
    const std::array<InstrumentId, 0U> restricted{};
    auto& risk_kernel = route_kernel.configure_account_risk(
        make_risk_configuration(), accounts, clients, restricted);
    MissingReceiptCommitLog commit_log;
    VenueTxQueues venue_one;
    VenueTxQueues venue_two;
    DeterministicEncoder encoder_one;
    DeterministicEncoder encoder_two;
    FixedVenueRegistry registry;
    assert(registry.register_venue(kVenueOne, venue_one, encoder_one) ==
           VenueRegistrationStatus::Registered);
    assert(registry.register_venue(kVenueTwo, venue_two, encoder_two) ==
           VenueRegistrationStatus::Registered);
    assert(registry.seal());
    DispatchPipeline pipeline(
        route_kernel,
        commit_log,
        registry,
        {kLeadershipEpoch, kConfigurationGeneration});
    const auto views = live_views();
    const DispatchPipelineResult result = pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata());
    assert(result.status == DispatchPipelineStatus::CommitReceiptInvalid);
    assert(result.recovery.required);
    assert(!result.recovery.durable_locator_complete);
    assert(result.recovery.commit_seq == 0U);
    assert(result.recovery.producer_sequence == metadata().producer_sequence);
    assert(result.recovery.applied_phase == RecoveryCommitPhase::DurableOnly);
    assert(std::all_of(
        result.recovery.record_hash.begin(),
        result.recovery.record_hash.end(),
        [](const std::byte value) noexcept { return value == std::byte{}; }));
    assert(pipeline.fail_stopped());
    assert(commit_log.append_calls == 1U);
    assert(risk_kernel.metadata().active_parents == 0U);
    assert(route_kernel.active_parent_count() == 0U);
    assert(venue_one.normal_size_approx() == 0U);
    assert(venue_two.normal_size_approx() == 0U);
    const DispatchPipelineResult stopped = pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata(92U, 1'060U));
    assert(stopped.status == DispatchPipelineStatus::FailStopped);
    assert(commit_log.append_calls == 1U);
}

void test_corrupt_receipt_and_ring_fram_hot_path_zero_alloc() {
    {
        const auto views = live_views();
        Fixture fixture;
        fixture.recorder.fault = RecorderFault::CorruptReturnedReceipt;
        const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
            make_command(), make_parent(), views, metadata());
        assert(result.status == DispatchPipelineStatus::CommitReceiptInvalid);
        assert(result.recovery.required);
        assert(result.recovery.applied_phase == RecoveryCommitPhase::DurableOnly);
        assert_no_committed_state(fixture);
    }
    {
        // End-to-end 2-child dispatch + TxOwner poll over RingFramCommitLog:
        // verifies <= 128 B hot-path intent record and zero heap allocations.
        const auto candidates = candidate_table();
        const CoreConfiguration route_configuration = make_route_configuration();
        RouteKernel route_kernel(
            route_configuration,
            *candidates,
            WireIdentityMode::ReferenceGeneric);
        const auto accounts = account_configuration();
        const auto clients = client_configuration();
        const std::array<InstrumentId, 0U> restricted{};
        route_kernel.configure_account_risk(
            make_risk_configuration(), accounts, clients, restricted);
        recorder::RingFramCommitLog fram_log({16U, 4U, 2U, false});
        VenueTxQueues venue_one;
        VenueTxQueues venue_two;
        DeterministicEncoder encoder_one;
        DeterministicEncoder encoder_two;
        FixedVenueRegistry registry;
        assert(registry.register_venue(kVenueOne, venue_one, encoder_one) ==
               VenueRegistrationStatus::Registered);
        assert(registry.register_venue(kVenueTwo, venue_two, encoder_two) ==
               VenueRegistrationStatus::Registered);
        assert(registry.seal());
        DispatchPipeline pipeline(
            route_kernel,
            fram_log,
            registry,
            {kLeadershipEpoch, kConfigurationGeneration});
        const auto views = live_views();
        DispatchPipelineResult dispatched;
        {
            allocation_probe::Scope probe;
            dispatched = pipeline.try_dispatch(
                make_command(), make_parent(), views, metadata());
            assert(probe.allocations() == 0U);
        }
        assert(dispatched.dispatched());
        assert(dispatched.child_count == 2U);
        assert(dispatched.committed_intent_bytes ==
               kTwoChildDispatchIntentBytes);
        assert(dispatched.committed_intent_bytes <= 128U);
        assert(fram_log.durable_high_water() == 1U);
    }
}


class CountingTransport final : public IFrameTransport {
public:
    [[nodiscard]] TransportWriteResult try_transmit(
        const std::span<const std::byte> frame) noexcept override {
        ++calls;
        last_size = frame.size();
        if (!frame.empty()) {
            first_byte = frame[0];
        }
        return result;
    }

    TransportWriteResult result{TransportWriteResult::Sent};
    std::uint64_t calls{};
    std::size_t last_size{};
    std::byte first_byte{};
};


[[nodiscard]] recorder::CommitSeq commit_test_intent(
    recorder::ICommitLog& commit_log,
    const recorder::DurabilityLane lane = recorder::DurabilityLane::Normal,
    const std::uint64_t producer_sequence = 1U) {
    const std::array payload{std::byte{0x55U}, std::byte{0xAAU}};
    const recorder::CommitSeq seq = commit_log.commit_sync(
        payload,
        lane,
        producer_sequence,
        kLeadershipEpoch,
        kConfigurationGeneration);
    assert(seq != recorder::kInvalidCommitSeq);
    return seq;
}

[[nodiscard]] EncodedFrame frame(
    const std::uint32_t venue,
    const std::uint64_t child,
    const std::uint64_t attempt,
    const DispatchClass dispatch_class,
    const std::byte marker) noexcept {
    EncodedFrame output;
    output.venue_id = venue;
    output.child_id = child;
    output.dispatch_attempt_id = attempt;
    output.leadership_epoch = kLeadershipEpoch;
    output.configuration_generation = kConfigurationGeneration;
    output.venue_session_id = 1U;
    output.venue_session_epoch = 1U;
    output.ownership_generation = 1U;
    output.dispatch_class = dispatch_class;
    output.size = 1U;
    output.storage[0] = marker;
    assert(output.valid());
    return output;
}

void test_permissive_risk_helpers_enable_pure_routing_unit_tests() {
    const auto candidates = candidate_table();
    CoreConfiguration route_config;
    route_config.risk.generation = kRiskGeneration;
    route_config.algorithms.push_back({kInstrument, RoutingAlgorithm::PricePriority});
    route_config.risk.instruments.push_back(
        InstrumentRiskLimit::permissive(kInstrument));
    route_config.risk.venues.push_back(VenueRiskLimit::permissive(kVenueOne));
    route_config.risk.venues.push_back(VenueRiskLimit::permissive(kVenueTwo));
    route_config.maximum_aggressive_venues = 2U;

    RouteKernel route_kernel(
        route_config,
        *candidates,
        WireIdentityMode::ReferenceGeneric);
    const std::array accounts{risk::AccountRiskConfig::permissive(kAccount)};
    const std::array clients{
        risk::ClientRiskConfig::permissive(kClient, kAccount)};
    const std::array<InstrumentId, 0U> restricted{};
    route_kernel.configure_account_risk(
        risk::RiskKernelConfig::permissive(
            kRiskGeneration, kConfigurationGeneration),
        accounts,
        clients,
        restricted);

    recorder::InMemoryCommitLog commit_log({16U, 4U, 4U, true});
    VenueTxQueues one;
    VenueTxQueues two;
    DeterministicEncoder enc_one;
    DeterministicEncoder enc_two;
    FixedVenueRegistry registry;
    assert(registry.register_venue(kVenueOne, one, enc_one) ==
           VenueRegistrationStatus::Registered);
    assert(registry.register_venue(kVenueTwo, two, enc_two) ==
           VenueRegistrationStatus::Registered);
    assert(registry.seal());

    DispatchPipeline pipeline(
        route_kernel,
        commit_log,
        registry,
        {kLeadershipEpoch, kConfigurationGeneration});
    const auto views = live_views();
    const DispatchPipelineResult result = pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata());
    assert(result.dispatched());
    assert(result.child_count == 2U);
    assert(result.committed_intent_bytes <= 128U);
}

void test_successful_dispatch_reaches_both_commit_gated_sessions() {
    Fixture fixture;
    const auto views = live_views();
    const DispatchPipelineResult result = fixture.pipeline.try_dispatch(
        make_command(), make_parent(), views, metadata());
    assert(result.dispatched());

    CountingTransport transport_one;
    CountingTransport transport_two;
    CommitGatedOrderEntrySession session_one(
        {kVenueOne.value(), 1U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        fixture.recorder,
        transport_one);
    CommitGatedOrderEntrySession session_two(
        {kVenueTwo.value(), 1U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        fixture.recorder,
        transport_two);
    TxOwner owner_one(fixture.venue_one, session_one);
    TxOwner owner_two(fixture.venue_two, session_two);
    {
        allocation_probe::Scope probe;
        assert(owner_one.poll_once() == TxPollResult::SentNormal);
        assert(owner_two.poll_once() == TxPollResult::SentNormal);
        assert(probe.allocations() == 0U);
    }
    assert(transport_one.calls == 1U);
    assert(transport_two.calls == 1U);
    assert(owner_one.statistics().sent_normal == 1U);
    assert(owner_two.statistics().sent_normal == 1U);
}

void assert_recovery_locator(
    const TxRecoveryRequirement& recovery,
    const EncodedFrame& failed,
    const recorder::CommitSeq commit_seq,
    const recorder::DurabilityLane lane,
    const SendResult rejection) {
    assert(recovery.required);
    assert(recovery.commit_seq == commit_seq);
    assert(recovery.leadership_epoch == failed.leadership_epoch);
    assert(recovery.configuration_generation ==
           failed.configuration_generation);
    assert(recovery.venue_id == failed.venue_id);
    assert(recovery.child_id == failed.child_id);
    assert(recovery.dispatch_attempt_id == failed.dispatch_attempt_id);
    assert(recovery.venue_session_id == failed.venue_session_id);
    assert(recovery.venue_session_epoch == failed.venue_session_epoch);
    assert(recovery.ownership_generation == failed.ownership_generation);
    assert(recovery.lane == lane);
    assert(recovery.rejection == rejection);
}

void test_nonambiguous_normal_rejection_preserves_cancel_lane() {
    recorder::InMemoryCommitLog commit_log({8U, 1U, 1U, false});
    const std::array frames{
        frame(
            kVenueOne.value(), 1U, 1U, DispatchClass::NewOrReplace,
            std::byte{0x4eU}),
        frame(
            kVenueOne.value(), 2U, 2U,
            DispatchClass::CancelOrReconcile, std::byte{0xccU}),
    };
    const recorder::CommitSeq cancel_seq = commit_test_intent(
        commit_log, recorder::DurabilityLane::Cancel, 1U);
    const recorder::CommitSeq uncommitted_seq =
        commit_log.durable_high_water() + 5U;
    VenueTxQueues queues;
    assert(queues.try_enqueue_normal(frames[0U], uncommitted_seq));
    CountingTransport transport;
    CommitGatedOrderEntrySession session(
        {kVenueOne.value(), 1U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        commit_log,
        transport);
    TxOwner owner(queues, session);
    assert(owner.poll_once() == TxPollResult::RecoveryRequired);
    assert(owner.statistics().last_rejection ==
           SendResult::MissingOrUncommittedSeq);
    assert(owner.recovery_required());
    const TxRecoveryRequirement recovery = owner.recovery_requirement();
    assert_recovery_locator(
        recovery,
        frames[0U],
        uncommitted_seq,
        recorder::DurabilityLane::Normal,
        SendResult::MissingOrUncommittedSeq);
    assert(!recovery.delivery_ambiguous);
    assert(!recovery.session_fatal);
    assert(!recovery.cancel_or_reconcile);
    assert(transport.calls == 0U);

    assert(queues.try_enqueue_cancel(frames[1U], cancel_seq));
    assert(owner.poll_once() == TxPollResult::SentCancel);
    assert(transport.calls == 1U);
    assert(owner.poll_once() == TxPollResult::RecoveryRequired);
    assert(owner.recovery_requirement() == recovery);
}

void test_ambiguous_transport_failure_blocks_all_lanes() {
    recorder::InMemoryCommitLog commit_log({8U, 1U, 1U, false});
    const std::array frames{
        frame(
            kVenueOne.value(), 10U, 10U, DispatchClass::NewOrReplace,
            std::byte{0x4eU}),
        frame(
            kVenueOne.value(), 11U, 11U,
            DispatchClass::CancelOrReconcile, std::byte{0xccU}),
    };
    const recorder::CommitSeq normal_seq =
        commit_test_intent(commit_log, recorder::DurabilityLane::Normal, 1U);
    const recorder::CommitSeq cancel_seq =
        commit_test_intent(commit_log, recorder::DurabilityLane::Cancel, 2U);
    VenueTxQueues queues;
    assert(queues.try_enqueue_normal(frames[0U], normal_seq));
    CountingTransport transport;
    transport.result = TransportWriteResult::Failed;
    CommitGatedOrderEntrySession session(
        {kVenueOne.value(), 1U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        commit_log,
        transport);
    TxOwner owner(queues, session);
    assert(owner.poll_once() == TxPollResult::RecoveryRequired);
    const TxRecoveryRequirement recovery = owner.recovery_requirement();
    assert_recovery_locator(
        recovery,
        frames[0U],
        normal_seq,
        recorder::DurabilityLane::Normal,
        SendResult::TransportFailure);
    assert(recovery.delivery_ambiguous);
    assert(!recovery.session_fatal);
    assert(!recovery.cancel_or_reconcile);
    assert(transport.calls == 1U);

    transport.result = TransportWriteResult::Sent;
    assert(queues.try_enqueue_cancel(frames[1U], cancel_seq));
    assert(owner.poll_once() == TxPollResult::RecoveryRequired);
    assert(queues.cancel_size_approx() == 1U);
    assert(transport.calls == 1U);
}

void test_cancel_or_session_failure_blocks_all_lanes() {
    recorder::InMemoryCommitLog commit_log({8U, 1U, 1U, false});
    const std::array cancel_frames{
        frame(
            kVenueOne.value(), 20U, 20U,
            DispatchClass::CancelOrReconcile, std::byte{0xc1U}),
        frame(
            kVenueOne.value(), 21U, 21U,
            DispatchClass::CancelOrReconcile, std::byte{0xc2U}),
    };
    const recorder::CommitSeq valid_cancel_seq =
        commit_test_intent(commit_log, recorder::DurabilityLane::Cancel, 1U);
    const recorder::CommitSeq uncommitted_cancel_seq = 99U;
    VenueTxQueues cancel_queues;
    assert(cancel_queues.try_enqueue_cancel(
        cancel_frames[0U], uncommitted_cancel_seq));
    assert(cancel_queues.try_enqueue_cancel(
        cancel_frames[1U], valid_cancel_seq));
    CountingTransport cancel_transport;
    CommitGatedOrderEntrySession cancel_session(
        {kVenueOne.value(), 1U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        commit_log,
        cancel_transport);
    TxOwner cancel_owner(cancel_queues, cancel_session);
    assert(cancel_owner.poll_once() == TxPollResult::RecoveryRequired);
    const TxRecoveryRequirement cancel_recovery =
        cancel_owner.recovery_requirement();
    assert(cancel_recovery.cancel_or_reconcile);
    assert(!cancel_recovery.delivery_ambiguous);
    assert(cancel_owner.poll_once() == TxPollResult::RecoveryRequired);
    assert(cancel_queues.cancel_size_approx() == 1U);
    assert(cancel_transport.calls == 0U);

    const std::array session_frames{
        frame(
            kVenueOne.value(), 30U, 30U, DispatchClass::NewOrReplace,
            std::byte{0x4eU}),
        frame(
            kVenueOne.value(), 31U, 31U,
            DispatchClass::CancelOrReconcile, std::byte{0xccU}),
    };
    const recorder::CommitSeq session_normal =
        commit_test_intent(commit_log, recorder::DurabilityLane::Normal, 2U);
    const recorder::CommitSeq session_cancel =
        commit_test_intent(commit_log, recorder::DurabilityLane::Cancel, 3U);
    VenueTxQueues session_queues;
    assert(session_queues.try_enqueue_normal(
        session_frames[0U], session_normal));
    CountingTransport session_transport;
    CommitGatedOrderEntrySession wrong_session(
        {kVenueOne.value(), 2U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        commit_log,
        session_transport);
    TxOwner session_owner(session_queues, wrong_session);
    assert(session_owner.poll_once() == TxPollResult::RecoveryRequired);
    const TxRecoveryRequirement session_recovery =
        session_owner.recovery_requirement();
    assert(session_recovery.session_fatal);
    assert(!session_recovery.delivery_ambiguous);
    assert(session_recovery.rejection == SendResult::WrongVenue);
    assert(session_queues.try_enqueue_cancel(
        session_frames[1U], session_cancel));
    assert(session_owner.poll_once() == TxPollResult::RecoveryRequired);
    assert(session_queues.cancel_size_approx() == 1U);
    assert(session_transport.calls == 0U);
}

void test_cancel_priority_survives_normal_saturation() {
    // 5 total slots: 3 normal + 1 cancel reserved + 1 reconciliation reserved.
    recorder::InMemoryCommitLog commit_log({5U, 1U, 1U, false});
    const std::array frames{
        frame(
            kVenueOne.value(), 1U, 1U, DispatchClass::NewOrReplace,
            std::byte{0x4eU}),
        frame(
            kVenueOne.value(), 2U, 2U,
            DispatchClass::CancelOrReconcile, std::byte{0xccU}),
    };
    const recorder::CommitSeq normal_seq =
        commit_test_intent(commit_log, recorder::DurabilityLane::Normal, 1U);
    static_cast<void>(
        commit_test_intent(commit_log, recorder::DurabilityLane::Normal, 2U));
    static_cast<void>(
        commit_test_intent(commit_log, recorder::DurabilityLane::Normal, 3U));
    // Normal commit lane is now completely saturated; cancel still commits!
    const std::array filler{std::byte{0x11U}};
    assert(commit_log.commit_sync(
               filler,
               recorder::DurabilityLane::Normal,
               4U,
               kLeadershipEpoch,
               kConfigurationGeneration) == recorder::kInvalidCommitSeq);
    const recorder::CommitSeq cancel_seq =
        commit_test_intent(commit_log, recorder::DurabilityLane::Cancel, 4U);

    VenueTxQueues queues;
    for (std::uint64_t child = 1U; child <= 64U; ++child) {
        static_cast<void>(child);
        assert(queues.try_enqueue_normal(frames[0U], normal_seq));
    }
    assert(queues.normal_available_approx() == 0U);
    assert(queues.try_enqueue_cancel(frames[1U], cancel_seq));
    CountingTransport transport;
    CommitGatedOrderEntrySession session(
        {kVenueOne.value(), 1U, 1U, kLeadershipEpoch, kConfigurationGeneration},
        commit_log,
        transport);
    TxOwner owner(queues, session);
    assert(owner.poll_once() == TxPollResult::SentCancel);
    assert(transport.calls == 1U);
    assert(transport.first_byte == std::byte{0xccU});
    assert(owner.poll_once() == TxPollResult::SentNormal);
    assert(transport.calls == 2U);
    assert(transport.first_byte == std::byte{0x4eU});
}


void live_replace_waits_for_terminal_and_releases_racing_fill_risk() {
    RouteKernel kernel(make_route_configuration(), *candidate_table(), WireIdentityMode::ReferenceGeneric);
    auto views = live_views();
    const auto request = make_parent(1, 4, Price{100});
    const auto plan = kernel.plan(request, views, 1'050);
    assert(plan.accepted() && plan.plan.allocation_count == 1);
    assert(kernel.commit(plan.plan, views, 1'051).committed());
    const auto first = *kernel.child(plan.plan.planned_children[0].child_order_id);
    adapters::NormalizedExecutionReport trade;
    trade.venue = first.venue;
    trade.session_epoch = first.venue_session_epoch;
    trade.wire_order_id.assign(reinterpret_cast<const char*>(first.wire_identity.bytes.data()), first.wire_identity.size);
    trade.execution_id = "RACING";
    trade.kind = adapters::ExecutionKind::Trade;
    trade.status = NormalizedOrderStatus::PartiallyFilled;
    trade.last_price = Price{100};
    trade.last_quantity = Quantity{1};
    trade.cumulative_quantity = Quantity{1};
    trade.leaves_quantity = Quantity{3};
    auto canceled = trade;
    canceled.execution_id = "CANCEL";
    canceled.kind = adapters::ExecutionKind::Canceled;
    canceled.status = NormalizedOrderStatus::Canceled;
    canceled.last_quantity.reset();
    canceled.last_price.reset();
    canceled.leaves_quantity = Quantity{};
    adapters::LocalDispatchResult local;
    local.child = first.child;
    local.state = adapters::LocalDispatchState::AcceptedLocally;
    local.kind = adapters::DispatchAttemptKind::New;
    local.venue = first.venue;
    local.session_epoch = first.venue_session_epoch;
    local.wire_order_id = trade.wire_order_id;
    InlineWireIdentity cancel_wire;
    cancel_wire.bytes[0] = std::byte{'C'};
    cancel_wire.size = 1;
    const ParentReplace replacement{request.id, Quantity{5}, Price{100}};
    for (auto& view : views) ++view.tx_credit_generation;
    {
        allocation_probe::Scope probe;
        assert(kernel.request_status(request) == RequestStatus::Replay);
        local.attempt_id = kernel.begin_dispatch(first.child, local.kind);
        assert(local.attempt_id && kernel.dispatch_result(local).status == LiveStatus::Applied);
        const auto cancel = kernel.replace(replacement);
        assert(cancel.cancel_count == 1 && cancel.cancel_children.front() == first.child && !cancel.replacement);
        assert(kernel.replace(replacement).status == LiveStatus::Duplicate);
        assert(kernel.begin_dispatch(first.child, adapters::DispatchAttemptKind::Cancel, cancel_wire));
        assert(!kernel.execution(trade).replacement);
        assert(kernel.child(first.child)->state == ChildState::CancelPending);
        assert(kernel.execution(trade).status == LiveStatus::Duplicate);
        assert(kernel.instrument_counters(kInstrument).gross_outstanding == Quantity{3});
        const auto ready = kernel.execution(canceled);
        assert(ready.replacement && ready.replacement->quantity == Quantity{4});
        assert(kernel.instrument_counters(kInstrument).gross_outstanding == Quantity{});
        const auto next = kernel.plan(*ready.replacement, views, 1'055);
        assert(next.accepted() && kernel.commit(next.plan, views, 1'056).committed());
        const auto second = kernel.child(next.plan.planned_children[0].child_order_id);
        assert(second && second->parent_revision == 2 && second->ordered == Quantity{4});
        assert(kernel.child(first.child)->state == ChildState::Canceled);
        assert(kernel.parent(request.id)->filled == Quantity{1} && kernel.parent(request.id)->requested_total == Quantity{5});
        assert(probe.allocations() == 0);
    }
}

void live_execution_dedup_is_per_venue_and_reordered_reports_reduce_risk_once() {
    RouteKernel kernel(make_route_configuration(), *candidate_table(), WireIdentityMode::ReferenceGeneric);
    auto views = live_views();
    const auto order = make_parent();
    const auto plan = kernel.plan(order, views, 1'050);
    assert(plan.accepted() && plan.plan.allocation_count == 2);
    assert(kernel.commit(plan.plan, views, 1'051).committed());
    auto report = [&](std::size_t n, const char* id, std::uint64_t last, std::uint64_t cum, NormalizedOrderStatus status) {
        const auto c = *kernel.child(plan.plan.planned_children[n].child_order_id);
        adapters::NormalizedExecutionReport e;
        e.venue = c.venue;
        e.session_epoch = c.venue_session_epoch;
        e.wire_order_id.assign(reinterpret_cast<const char*>(c.wire_identity.bytes.data()), c.wire_identity.size);
        e.execution_id = id;
        e.kind = adapters::ExecutionKind::Trade;
        e.status = status;
        e.last_price = c.limit_price;
        e.last_quantity = Quantity{last};
        e.cumulative_quantity = Quantity{cum};
        e.leaves_quantity = Quantity{c.ordered.units - cum};
        return e;
    };
    const auto final_a = report(0, "SAME", 2, 4, NormalizedOrderStatus::Filled);
    const auto partial_a = report(0, "FIRST", 2, 2, NormalizedOrderStatus::PartiallyFilled);
    const auto final_b = report(1, "SAME", 6, 6, NormalizedOrderStatus::Filled);
    allocation_probe::Scope probe;
    assert(kernel.execution(final_a).status == LiveStatus::Applied);
    assert(kernel.execution(final_a).status == LiveStatus::Duplicate);
    assert(kernel.instrument_counters(kInstrument).gross_outstanding == Quantity{10});
    assert(kernel.execution(final_b).status == LiveStatus::Applied);
    assert(kernel.instrument_counters(kInstrument).gross_outstanding == Quantity{4});
    assert(kernel.execution(partial_a).status == LiveStatus::Applied);
    assert(kernel.instrument_counters(kInstrument).gross_outstanding == Quantity{});
    assert(kernel.parent(order.id)->filled == Quantity{10});
    assert(kernel.parent(order.id)->state == ParentState::Filled);
    assert(probe.allocations() == 0);
}

void completed_history_recycles_active_slots_without_forgetting_nonmonotone_ids() {
    auto config = make_route_configuration();
    config.capacities.parents = 1;
    config.capacities.completed_parents = 2;
    config.capacities.archived_children = 2;
    const auto table = candidate_table();
    RouteKernel kernel(config, *table, WireIdentityMode::ReferenceGeneric);
    auto views = live_views();
    const auto empty = kernel.save_state();
    const auto first = make_parent(90, 1, Price{100});
    const auto second = make_parent(12, 1, Price{100});
    const auto third = make_parent(3, 1, Price{100});
    for (const auto& order : {first, second, third}) {
        for (auto& view : views) ++view.tx_credit_generation;
        allocation_probe::Scope probe;
        const auto plan = kernel.plan(order, views, 1'050);
        assert(plan.accepted() && kernel.commit(plan.plan, views, 1'051).committed());
        assert(kernel.release_child(order.id, kVenueOne) == ReleaseStatus::Released);
        assert(kernel.active_parent_count() == 0);
        assert(probe.allocations() == 0);
    }
    const auto image = kernel.save_state();
    {
        allocation_probe::Scope probe;
        kernel.restore_committed_state(empty);
        assert(kernel.request_status(first) == RequestStatus::New);
        kernel.restore_committed_state(image);
        assert(kernel.request_status(first) == RequestStatus::Replay);
        assert(probe.allocations() == 0);
    }
    assert(kernel.save_state() == image);
    RouteKernel restarted(config, *table, WireIdentityMode::ReferenceGeneric);
    restarted.restore_state(image);
    const auto snapshot = restarted.inspect();
    assert(snapshot.parents.size() == 3 && snapshot.children.size() == 3);
    for (const auto& order : {first, second, third}) {
        assert(restarted.request_status(order) == RequestStatus::Replay);
        auto conflict = order;
        conflict.quantity = Quantity{2};
        assert(restarted.request_status(conflict) == RequestStatus::Conflict);
    }
    assert(restarted.plan(make_parent(70, 1), views, 1'052).status == PlanStatus::CapacityExceeded);
    assert(restarted.instrument_counters(kInstrument).gross_outstanding == Quantity{});
}

void configured_lifecycle_capacity_preserves_ownership() {
    auto config = make_route_configuration();
    config.capacities.parents = 1;
    config.capacities.executions = 6;
    config.capacities.archived_children = 0;
    RouteKernel kernel(config, *candidate_table(), WireIdentityMode::ReferenceGeneric);
    auto views = live_views();

    // 5-lot IOC at 101 splits 4 + 1 -> needs (4+2) + (1+2) = 9 > 6: refused pre-commit with zero allocations.
    const auto oversized = make_parent(99, 5, Price{101});
    const auto request = make_parent(1, 4, Price{100});
    PlanResult plan;
    {
        allocation_probe::Scope plan_probe;
        const auto refused = kernel.plan(oversized, views, 1'049);
        assert(refused.status == PlanStatus::CapacityExceeded);
        assert(refused.execution_capacity_exceeded);

        // 4-lot child needs 4 + 2 = 6 == 6: admitted cleanly.
        plan = kernel.plan(request, views, 1'050);
        assert(plan.accepted() && kernel.commit(plan.plan, views, 1'051).committed());
        assert(plan_probe.allocations() == 0);
    }
    const auto child = *kernel.child(plan.plan.planned_children[0].child_order_id);
    adapters::NormalizedExecutionReport ack;
    ack.venue = child.venue;
    ack.session_epoch = child.venue_session_epoch;
    ack.wire_order_id.assign(reinterpret_cast<const char*>(child.wire_identity.bytes.data()), child.wire_identity.size);
    ack.execution_id = "ONE";
    ack.status = NormalizedOrderStatus::Working;
    auto repeat_status = ack;
    repeat_status.execution_id = "TWO";
    allocation_probe::Scope probe;
    assert(kernel.execution(ack).status == LiveStatus::Applied);
    assert(kernel.execution(ack).status == LiveStatus::Duplicate);
    // Repeated non-advancing status is harmless and preserves fill/terminal credits.
    assert(kernel.execution(repeat_status).status == LiveStatus::Applied);
    assert(kernel.child(child.child)->state == ChildState::Working);
    assert(kernel.child(child.child)->quantity == Quantity{4});
    // archived_children == 0 still blocks replace cleanly with CapacityExceeded.
    assert(kernel.replace({request.id, Quantity{3}, Price{100}}).status == LiveStatus::CapacityExceeded);
    assert(kernel.plan(make_parent(2, 1), views, 1'052).status == PlanStatus::CapacityExceeded);
    assert(kernel.instrument_counters(kInstrument).gross_outstanding == Quantity{4});
    assert(probe.allocations() == 0);
}
}  // namespace

int main() {
    test_owner_checkpoint_restores_account_and_client();
    live_replace_waits_for_terminal_and_releases_racing_fill_risk();
    live_execution_dedup_is_per_venue_and_reordered_reports_reduce_risk_once();
    configured_lifecycle_capacity_preserves_ownership();
    completed_history_recycles_active_slots_without_forgetting_nonmonotone_ids();
    test_permissive_risk_helpers_enable_pure_routing_unit_tests();
    test_success_one_append_exact_frames_and_conservation();
    test_partial_ioc_releases_unrouted_risk_and_replays_exact_durable_bytes();
    test_partial_ioc_generation_exhaustion_is_rejected_before_durability();
    test_duplicate_conflict_and_loop_reject_before_append();
    test_all_preappend_failures_leave_both_kernels_unchanged();
    test_posttoken_risk_commit_mismatch_is_durable_only_failstop();
    test_posttoken_route_commit_mismatch_reports_risk_committed();
    test_partial_route_commit_mismatch_reports_remainder_released();
    test_queue_ownership_violation_latches_both_commits();
    test_missing_receipt_is_explicit_incomplete_locator_failstop();
    test_corrupt_receipt_and_ring_fram_hot_path_zero_alloc();
    test_successful_dispatch_reaches_both_commit_gated_sessions();
    test_nonambiguous_normal_rejection_preserves_cancel_lane();
    test_ambiguous_transport_failure_blocks_all_lanes();
    test_cancel_or_session_failure_blocks_all_lanes();
    test_cancel_priority_survives_normal_saturation();
    return 0;
}
