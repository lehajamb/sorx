#include "sorx/adapters/mockx_fix44.hpp"
#include "sorx/runtime.hpp"
#include "sorx/recorder/flight_recorder.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <malloc.h>
#endif

namespace {
// This isolated process counts both the polling caller and all runtime workers.
// The driver prepares the normalized FIX reports before each measured call.
std::atomic<bool> measuring{false};
std::atomic<std::size_t> allocations{0};

void count_allocation() noexcept {
    if (measuring.load(std::memory_order_acquire)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
}

void free_aligned(void* memory) noexcept {
#ifdef _WIN32
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}
}  // namespace

#if defined(_MSC_VER)
#define SORX_NOINLINE_ALLOC_HOOK __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define SORX_NOINLINE_ALLOC_HOOK __attribute__((noinline))
#else
#define SORX_NOINLINE_ALLOC_HOOK
#endif

SORX_NOINLINE_ALLOC_HOOK void* operator new(std::size_t size) {
    count_allocation();
    if (void* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc{};
}
SORX_NOINLINE_ALLOC_HOOK void* operator new[](std::size_t size) { return ::operator new(size); }
SORX_NOINLINE_ALLOC_HOOK void operator delete(void* memory) noexcept { std::free(memory); }
SORX_NOINLINE_ALLOC_HOOK void operator delete[](void* memory) noexcept { std::free(memory); }
SORX_NOINLINE_ALLOC_HOOK void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
SORX_NOINLINE_ALLOC_HOOK void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

SORX_NOINLINE_ALLOC_HOOK void* operator new(std::size_t size, std::align_val_t align) {
    count_allocation();
    const auto alignment = static_cast<std::size_t>(align);
    size = size ? size : 1;
#ifdef _WIN32
    if (void* memory = _aligned_malloc(size, alignment)) return memory;
#else
    void* memory = nullptr;
    if (posix_memalign(&memory, alignment, size) == 0) return memory;
#endif
    throw std::bad_alloc{};
}
SORX_NOINLINE_ALLOC_HOOK void* operator new[](std::size_t size, std::align_val_t align) { return ::operator new(size, align); }
SORX_NOINLINE_ALLOC_HOOK void operator delete(void* memory, std::align_val_t) noexcept { free_aligned(memory); }
SORX_NOINLINE_ALLOC_HOOK void operator delete[](void* memory, std::align_val_t) noexcept { free_aligned(memory); }
SORX_NOINLINE_ALLOC_HOOK void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { free_aligned(memory); }
SORX_NOINLINE_ALLOC_HOOK void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { free_aligned(memory); }

namespace {
using namespace sorx;
namespace mx = sorx::adapters::mockx;

std::vector<mx::MockXFix44WireIdentityBinding> bindings(const config::ValidatedConfiguration& config) {
    std::vector<mx::MockXFix44WireIdentityBinding> result;
    for (const auto& venue : config.venues) {
        result.push_back({{venue.id, venue.order_entry_profile_id, venue.order_entry_profile,
            venue.order_entry_session_identity, venue.dictionary_identity, venue.sender_comp_id,
            venue.target_comp_id}, {}});
    }
    return result;
}

class JournalDirectory {
public:
    JournalDirectory() {
        const auto base = std::filesystem::temp_directory_path();
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            const auto time = std::chrono::steady_clock::now().time_since_epoch().count();
            path = base / ("sorx-runtime-allocation-" + std::to_string(time) + "-" + std::to_string(attempt));
            if (std::filesystem::create_directory(path)) return;
        }
        throw std::runtime_error("could not create allocation test directory");
    }
    ~JournalDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

void publish_live(SorRuntime& runtime, const config::VenueConfiguration& venue, InstrumentId instrument, Price ask) {
    md::BookView book;
    book.venue = venue.id;
    book.instrument = instrument;
    book.channel = venue.market_data_channel_id;
    book.profile = venue.market_data_profile_id;
    book.feed_session_epoch = book.view_generation = book.recovery_generation = 1;
    book.local_receive_time_ns = book.last_applied_sequence = 10;
    book.local_publication_time_ns = book.next_sequence = 11;
    book.feed_state = MarketDataState::Live;
    book.trading_state = InstrumentState::Trading;
    assert(book.push_ask({ask, Quantity{1000}, 1}));
    assert(book.valid());
    assert(runtime.publish(OrderEntrySessionEvent{venue.id, 600'000'000'000'000'037ULL, OrderEntryState::Ready}));
    assert(runtime.publish(RuntimeViewPublishedEvent{instrument, {venue.id, 1, book,
        MarketDataState::Live, OrderEntryState::Ready, EgressState::Ready, InstrumentState::Trading,
        true, true, true}}));
}

CandidateRuntimeView make_allocation_view(
    const config::VenueConfiguration& venue,
    const InstrumentId instrument,
    const std::uint64_t generation,
    const Price ask,
    const std::size_t depth_levels,
    const bool live = true) {
    md::BookView book;
    book.venue = venue.id;
    book.instrument = instrument;
    book.channel = venue.market_data_channel_id;
    book.profile = venue.market_data_profile_id;
    book.feed_session_epoch = 1U;
    book.recovery_generation = 1U;
    book.view_generation = generation;
    book.last_applied_sequence = 100U + generation;
    book.next_sequence = 101U + generation;
    book.local_receive_time_ns = 100U + generation;
    book.local_publication_time_ns = 101U + generation;
    book.feed_state = live ? MarketDataState::Live : MarketDataState::Failed;
    book.trading_state = InstrumentState::Trading;
    for (std::size_t lvl = 0U; lvl < depth_levels; ++lvl) {
        assert(book.push_bid({
            Price{ask.units - 2 - static_cast<std::int64_t>(lvl)},
            Quantity{1000U},
            1U}));
        assert(book.push_ask({
            Price{ask.units + static_cast<std::int64_t>(lvl)},
            Quantity{1000U},
            1U}));
    }
    assert(book.valid());
    return CandidateRuntimeView{
        venue.id,
        generation,
        book,
        live ? MarketDataState::Live : MarketDataState::Failed,
        OrderEntryState::Ready,
        EgressState::Ready,
        InstrumentState::Trading,
        live,
        true,
        true,
    };
}

ExecutionReportEvent fill(const adapters::NewOrderIntent& intent, std::string id,
                          unsigned last, unsigned cumulative, unsigned leaves) {
    const std::array<mx::FixField, 8> fields{{{11, intent.wire_order_id}, {17, std::move(id)},
        {150, "F"}, {39, leaves ? "1" : "2"}, {14, std::to_string(cumulative)},
        {151, std::to_string(leaves)}, {32, std::to_string(last)}, {31, "1.00"}}};
    auto normalized = mx::MockXFix44Profile({}).normalize_execution_report(intent.venue, intent.session_epoch, fields);
    assert(normalized.ok);
    return {std::move(normalized.report)};
}

struct Measurements {
    const char* medium;
    bool enabled{};
    bool passed{true};

    template<class Operation> auto run(const char* stage, Operation operation) {
        allocations.store(0, std::memory_order_relaxed);
        measuring.store(enabled, std::memory_order_release);
        auto value = operation();
        measuring.store(false, std::memory_order_release);
        const auto count = allocations.load(std::memory_order_relaxed);
        if (enabled && count != 0) {
            std::fprintf(stderr, "%s %s: expected zero allocations, observed %zu\n", medium, stage, count);
            passed = false;
        }
        return value;
    }
};

void cancel_remaining(SorRuntime& runtime, SorRuntime::EgressBuffer& buffer,
                      adapters::NewOrderIntent original, Measurements& probe) {
    assert(probe.run("direct cancel", [&] { return runtime.cancel(original.parent); }).accepted());
    const auto* effect = probe.run("cancel dispatch start", [&] { return runtime.poll_egress_into(buffer); });
    assert(effect && std::holds_alternative<DispatchCancelEffect>(*effect));
    const auto& cancel = std::get<DispatchCancelEffect>(*effect).intent;
    assert(cancel.child == original.child && cancel.venue == original.venue);
    assert(cancel.session_epoch == original.session_epoch && cancel.wire_symbol == original.wire_symbol);
    assert(cancel.original_wire_order_id == original.wire_order_id && cancel.cancel_wire_order_id.size() > 23);
    assert(cancel.cancel_wire_order_id != original.wire_order_id && cancel.dispatch_attempt_id != 0);

    adapters::LocalDispatchResult accepted;
    accepted.child = cancel.child;
    accepted.kind = adapters::DispatchAttemptKind::Cancel;
    accepted.state = adapters::LocalDispatchState::AcceptedLocally;
    accepted.attempt_id = cancel.dispatch_attempt_id;
    accepted.venue = cancel.venue;
    accepted.session_epoch = cancel.session_epoch;
    accepted.wire_order_id = cancel.cancel_wire_order_id;
    assert(probe.run("cancel local dispatch", [&] { return runtime.publish(LocalDispatchEvent{std::move(accepted)}); }));

    const std::array<mx::FixField, 6> fields{{{11, cancel.cancel_wire_order_id}, {17, "exchange-terminal-cancel-report"},
        {150, "4"}, {39, "4"}, {14, "2"}, {151, "0"}}};
    auto terminal = mx::MockXFix44Profile({}).normalize_execution_report(cancel.venue, cancel.session_epoch, fields);
    assert(terminal.ok);
    assert(probe.run("cancel report", [&] { return runtime.publish(ExecutionReportEvent{std::move(terminal.report)}); }));
}

void reject_over_limit(SorRuntime& runtime, InstrumentId instrument, Quantity limit, Measurements& probe) {
    const ParentOrder oversized{ParentOrderId{24}, instrument, Side::Buy, Quantity{limit.units + 1U},
                                Price{100}, RoutingIntent::AggressiveIOC};
    const auto result = probe.run("first over-limit submit", [&] { return runtime.submit(oversized); });
    assert(!result.accepted() && result.error == CommandError::ParentQuantityLimit);
    const auto state = runtime.inspect();
    assert(state.parents.empty() && state.children.empty());
}

void exercise_duplicate_requests(SorRuntime& runtime, ParentOrder order, Measurements& probe) {
    auto conflicting = order;
    conflicting.quantity.units++;
    const auto conflict = probe.run("first conflicting duplicate", [&] { return runtime.submit(conflicting); });
    assert(!conflict.accepted() && conflict.error == CommandError::ConflictingParentId);
    const auto replay = probe.run("identical retry", [&] { return runtime.submit(order); });
    assert(replay.accepted() && replay.idempotent_replay);
    const auto state = runtime.inspect();
    assert(state.parents.size() == 1 && state.children.size() == 1 &&
           state.children.front().risk_reservation == order.quantity);
}

ParentOrder lifecycle_pressure(InstrumentId instrument) {
    return {ParentOrderId{500}, instrument, Side::Buy, Quantity{1000}, Price{100}, RoutingIntent::AggressiveIOC};
}

void reject_recorder_admission(SorRuntime& runtime, InstrumentId instrument,
                               const recorder::ICommitLog& ring, Measurements& probe) {
    const auto request = lifecycle_pressure(instrument);
    const auto before = runtime.inspect();
    const auto prior_high_water = ring.metadata().durable_high_water;
    assert(prior_high_water && before.parents.size() == 1 && before.children.size() == 1);
    const auto denied = probe.run("FRAM lifecycle admission rollback", [&] { return runtime.submit(request); });
    assert(!denied.accepted() && denied.error == CommandError::IngressSaturated && !denied.ingress_sequence);
    assert(ring.metadata().durable_high_water == prior_high_water);
    const auto after = runtime.inspect();
    assert(after.last_ingress_sequence == before.last_ingress_sequence);
    assert(after.parents.size() == 1 && after.children.size() == 1);
    assert(after.parents.front().order.id == before.parents.front().order.id);
    assert(after.children.front().id == before.children.front().id);
    assert(after.children.front().wire_order_id == before.children.front().wire_order_id);
    assert(after.children.front().filled == Quantity{2} && after.children.front().risk_reservation == Quantity{3});
}

void round_trip(SorRuntime& runtime, SorRuntime::EgressBuffer& buffer, VenueId venue,
                InstrumentId instrument, ParentOrderId id, Measurements& probe,
                bool cancel_after_partial = false, const recorder::ICommitLog* ring = nullptr) {
    const ParentOrder order{id, instrument, Side::Buy, Quantity{5}, Price{100}, RoutingIntent::AggressiveIOC};
    assert(probe.run("submit", [&] { return runtime.submit(order); }).accepted());
    if (id == ParentOrderId{1}) exercise_duplicate_requests(runtime, order, probe);
    const auto* effect = probe.run("dispatch start", [&] { return runtime.poll_egress_into(buffer); });
    assert(effect && std::holds_alternative<DispatchNewEffect>(*effect));
    const auto& intent = std::get<DispatchNewEffect>(*effect).intent;
    const auto child_id = intent.child;
    assert(intent.wire_order_id.size() > 23 && intent.wire_symbol.size() > 31);
    adapters::LocalDispatchResult accepted;
    accepted.child = intent.child;
    accepted.state = adapters::LocalDispatchState::AcceptedLocally;
    accepted.kind = adapters::DispatchAttemptKind::New;
    accepted.attempt_id = intent.dispatch_attempt_id;
    accepted.venue = venue;
    accepted.session_epoch = intent.session_epoch;
    accepted.wire_order_id = intent.wire_order_id;
    assert(probe.run("local dispatch", [&] { return runtime.publish(LocalDispatchEvent{std::move(accepted)}); }));

    auto partial = fill(intent, "exchange-partial-fill-report-" + std::to_string(id.value()), 2, 2, 3);
    assert(probe.run("partial fill", [&] { return runtime.publish(std::move(partial)); }));
    if (ring) reject_recorder_admission(runtime, instrument, *ring, probe);
    if (cancel_after_partial) {
        cancel_remaining(runtime, buffer, intent, probe);
    } else {
        auto terminal = fill(intent, "exchange-terminal-fill-report-" + std::to_string(id.value()), 3, 5, 0);
        assert(probe.run("terminal fill", [&] { return runtime.publish(std::move(terminal)); }));
    }

    const auto state = runtime.inspect();
    const auto expected_filled = cancel_after_partial ? Quantity{2} : order.quantity;
    const auto child = std::find_if(state.children.begin(), state.children.end(),
        [&](const auto& c) { return c.id == child_id; });
    assert(child != state.children.end() && child->filled == expected_filled && !child->risk_reservation);
    const auto parent = std::find_if(state.parents.begin(), state.parents.end(),
        [&](const auto& p) { return p.order.id == id; });
    assert(parent != state.parents.end() && parent->cumulative_filled == expected_filled);
    assert(parent->state == (cancel_after_partial ? ParentState::Canceled : ParentState::Filled));
}
bool exercise_medium(bool fram) {
    JournalDirectory directory;
    auto parsed = config::ConfigurationLoader::load_yaml_file(SORX_TEST_CONFIG);
    assert(parsed);
    RuntimeConfiguration config;
    config.validated = std::move(*parsed.configuration);
    for (auto& route : config.validated.routes)
        route.wire_symbol = "TEST-EXCHANGE-SYMBOL-LONGER-THAN-SSO-" + std::to_string(route.venue.value());
    config.validated.route_critical_hash = config::compute_route_critical_hash(config.validated);
    config.validated.route_critical_hash_hex = config::sha256_hex(config.validated.route_critical_hash);
    config.journal_path = directory.path / "orders.journal";
    config.checkpoint_interval_batches = 1;
    const auto venues = config.validated.venues;
    const auto venue = venues.front().id;
    const auto instrument = config.validated.instruments.front().id;
    const auto maximum_quantity = config.validated.core.risk.instruments.front().maximum_parent_quantity;
    auto factory = std::make_shared<mx::MockXFix44WireIdentityFactory>(bindings(config.validated));
    std::vector<std::byte> medium;
    std::unique_ptr<recorder::RingFramCommitLog> storage;
    if (fram) {
        constexpr recorder::CommitLogConfiguration verdin{2048, 128, 64, false};
        medium.resize(verdin.capacity * recorder::kRingFramSlotBytes);
        storage = std::make_unique<recorder::RingFramCommitLog>(
            medium, verdin.cancel_reserved_capacity, verdin.reconciliation_reserved_capacity);
    }
    const auto* ring = storage.get();
    SorRuntime runtime(std::move(config), factory, std::move(storage));
    auto buffer = runtime.prepare_egress(venue);
    for (const auto& configured : venues) {
        publish_live(runtime, configured, instrument, configured.id == venue ? Price{100} : Price{101});
    }
    assert(runtime.complete_recovery());
    Measurements probe{fram ? "FRAM" : "file"};
    // Drain startup notifications before measuring the first order.
    runtime.clear_report_sink();
    probe.enabled = true;
    assert(!probe.run("empty venue poll", [&] { return runtime.poll_egress_into(buffer); }));
    reject_over_limit(runtime, instrument, maximum_quantity, probe);
    round_trip(runtime, buffer, venue, instrument, ParentOrderId{1}, probe, false, ring);
    round_trip(runtime, buffer, venue, instrument, ParentOrderId{2}, probe);
    round_trip(runtime, buffer, venue, instrument, ParentOrderId{3}, probe, true);
    if (!fram) {
        // The identical book, risk configuration and venue can route all 1,000
        // units. The bounded medium rejects this order on its completion budget.
        const auto request = lifecycle_pressure(instrument);
        assert(probe.run("large file admission", [&] { return runtime.submit(request); }).accepted());
        const auto state = runtime.inspect();
        const auto child = std::find_if(state.children.begin(), state.children.end(),
                                        [&](const auto& c) { return c.parent == request.id; });
        assert(child != state.children.end() && child->venue == venue &&
               child->ordered == request.quantity && child->risk_reservation == request.quantity);
        assert(runtime.cancel(request.id).accepted());
    }
    return probe.passed;
}

bool exercise_fram_control_saturation() {
    auto parsed = config::ConfigurationLoader::load_yaml_file(SORX_TEST_CONFIG);
    assert(parsed);
    RuntimeConfiguration config;
    config.validated = std::move(*parsed.configuration);
    config.validated.core.capacities.parents = 16U;
    config.validated.core.capacities.completed_parents = 32U;
    config.validated.core.capacities.archived_children = 32U;
    config.validated.core.capacities.executions = 128U;
    config.validated.core.capacities.audit_payload_bytes = 1024U;
    for (auto& configured_venue : config.validated.venues) {
        configured_venue.normal_egress_capacity = 16U;
        configured_venue.cancel_egress_capacity = 16U;
    }
    for (auto& route : config.validated.routes) {
        route.wire_symbol =
            "TEST-EXCHANGE-SYMBOL-LONGER-THAN-SSO-" + std::to_string(route.venue.value());
    }
    config.validated.route_critical_hash =
        config::compute_route_critical_hash(config.validated);
    config.validated.route_critical_hash_hex =
        config::sha256_hex(config.validated.route_critical_hash);
    config.checkpoint_interval_batches = 64U;

    const auto venues = config.validated.venues;
    assert(venues.size() >= 2U);
    const auto& venue_one = venues[0];
    const auto& venue_two = venues[1];
    const auto instrument = config.validated.instruments.front().id;
    auto factory = std::make_shared<mx::MockXFix44WireIdentityFactory>(bindings(config.validated));

    // Compact bounded RingFRAM with reserved Cancel & Reconciliation lanes so
    // both lifecycle (!admission_fits) and full Normal-lane (!can_commit) saturation
    // are exercised deterministically under the global allocation probe.
    class NormalSaturableFramCommitLog final : public recorder::ICommitLog {
    public:
        explicit NormalSaturableFramCommitLog(
            std::span<std::byte> storage,
            const std::size_t cancel_reserved,
            const std::size_t reconciliation_reserved)
            : inner_(storage, cancel_reserved, reconciliation_reserved, false) {}

        std::atomic<bool> saturate_normal{false};

        [[nodiscard]] recorder::CommitStatus try_commit_sync(
            const recorder::DurabilityLane lane,
            const std::uint64_t producer_sequence,
            const std::uint64_t leadership_epoch,
            const std::uint64_t configuration_generation,
            const std::span<const std::byte> intent_bytes,
            recorder::CommitReceipt& receipt) noexcept override {
            if (lane == recorder::DurabilityLane::Normal &&
                saturate_normal.load(std::memory_order_acquire)) {
                return recorder::CommitStatus::CapacityReserved;
            }
            return inner_.try_commit_sync(
                lane, producer_sequence, leadership_epoch,
                configuration_generation, intent_bytes, receipt);
        }
        [[nodiscard]] recorder::CommitSeq durable_high_water() const noexcept override {
            return inner_.durable_high_water();
        }
        [[nodiscard]] recorder::ReadStatus read_intent(
            const recorder::CommitSeq seq,
            const std::span<std::byte> destination,
            std::size_t& actual_size,
            recorder::CommitReceipt& receipt) const noexcept override {
            return inner_.read_intent(seq, destination, actual_size, receipt);
        }
        [[nodiscard]] recorder::ReplayStatus replay(
            const recorder::ReplayRange range,
            recorder::ICommitReplaySink& sink) const noexcept override {
            return inner_.replay(range, sink);
        }
        [[nodiscard]] recorder::AcknowledgeStatus acknowledge(
            const recorder::CommitSeq through_seq) noexcept override {
            return inner_.acknowledge(through_seq);
        }
        [[nodiscard]] recorder::CommitLogMetadata metadata() const noexcept override {
            auto meta = inner_.metadata();
            if (saturate_normal.load(std::memory_order_acquire)) {
                meta.protected_normal_records = meta.normal_capacity;
            }
            return meta;
        }

    private:
        recorder::RingFramCommitLog inner_;
    };

    constexpr recorder::CommitLogConfiguration compact_fram{192U, 32U, 32U, false};
    std::vector<std::byte> medium(compact_fram.capacity * recorder::kRingFramSlotBytes);
    auto storage = std::make_unique<NormalSaturableFramCommitLog>(
        medium,
        compact_fram.cancel_reserved_capacity,
        compact_fram.reconciliation_reserved_capacity);
    auto* ring = storage.get();

    SorRuntime runtime(std::move(config), factory, std::move(storage));
    auto buffer = runtime.prepare_egress(venue_one.id);
    for (const auto& configured : venues) {
        publish_live(
            runtime,
            configured,
            instrument,
            configured.id == venue_one.id ? Price{100} : Price{101});
    }
    assert(runtime.complete_recovery());
    runtime.clear_report_sink();

    Measurements probe{"FRAM-control-saturation"};
    probe.enabled = true;

    // 1. Verify accepted steady-state control transitions & rejections are 0-allocation.
    std::uint64_t epoch_one = 600'000'000'000'000'038ULL;
    std::uint64_t view_gen_one = 2U;
    std::uint64_t view_gen_two = 2U;
    assert(probe.run("steady-state OrderEntrySessionEvent", [&] {
        return runtime.publish(OrderEntrySessionEvent{
            venue_one.id, epoch_one, OrderEntryState::Ready});
    }));
    const auto full_depth_view_one =
        make_allocation_view(venue_one, instrument, view_gen_one, Price{100}, md::kMaxDepthLevels);
    assert(probe.run("steady-state 32-level RuntimeViewPublishedEvent", [&] {
        return runtime.publish(RuntimeViewPublishedEvent{instrument, full_depth_view_one});
    }));
    assert(probe.run("steady-state set_venue_admin Down", [&] {
        return runtime.set_venue_admin(venue_two.id, AdminState::Down);
    }).accepted());
    assert(probe.run("steady-state set_venue_admin Up", [&] {
        return runtime.set_venue_admin(venue_two.id, AdminState::Up);
    }).accepted());

    // Rejected stale control transitions must also allocate 0 bytes.
    const auto stale_view =
        make_allocation_view(venue_one, instrument, 1U, Price{100}, 1U);
    assert(!probe.run("rejected stale RuntimeViewPublishedEvent", [&] {
        return runtime.publish(RuntimeViewPublishedEvent{instrument, stale_view});
    }));
    assert(!probe.run("rejected stale OrderEntrySessionEvent", [&] {
        return runtime.publish(OrderEntrySessionEvent{
            venue_one.id, epoch_one - 1U, OrderEntryState::Ready});
    }));

    // 2. Establish one working partially-filled child on Venue 1, then
    // saturate the FRAM Normal lane (all while allocation counting stays active!).
    const ParentOrder resting{
        ParentOrderId{700U}, instrument, Side::Buy,
        Quantity{5U}, Price{100}, RoutingIntent::AggressiveIOC};
    assert(probe.run("resting order submit", [&] {
        return runtime.submit(resting);
    }).accepted());
    const auto* effect = probe.run("resting order dispatch start", [&] {
        return runtime.poll_egress_into(buffer);
    });
    assert(effect && std::holds_alternative<DispatchNewEffect>(*effect));
    const adapters::NewOrderIntent resting_intent =
        std::get<DispatchNewEffect>(*effect).intent;
    {
        adapters::LocalDispatchResult accepted;
        accepted.child = resting_intent.child;
        accepted.state = adapters::LocalDispatchState::AcceptedLocally;
        accepted.kind = adapters::DispatchAttemptKind::New;
        accepted.attempt_id = resting_intent.dispatch_attempt_id;
        accepted.venue = venue_one.id;
        accepted.session_epoch = resting_intent.session_epoch;
        accepted.wire_order_id = resting_intent.wire_order_id;
        assert(probe.run("resting order local dispatch", [&] {
            return runtime.publish(LocalDispatchEvent{std::move(accepted)});
        }));
    }
    auto partial_fill =
        fill(resting_intent, "exchange-partial-fill-control-sat-700", 2U, 2U, 3U);
    assert(probe.run("resting order partial fill", [&] {
        return runtime.publish(std::move(partial_fill));
    }));

    // Exercise pure RingFRAM !admission_fits rollback on an oversized lifecycle order
    // (keeping held == 0 with only the live partially-filled working order active), then
    // engage full FRAM Normal-lane !can_commit saturation across all 3 control events.
    const ParentOrder oversized{
        ParentOrderId{701U}, instrument, Side::Buy,
        Quantity{120U}, Price{100}, RoutingIntent::AggressiveIOC};
    const auto denied_submit = probe.run("FRAM lifecycle admission rollback", [&] {
        return runtime.submit(oversized);
    });
    assert(!denied_submit.accepted() &&
           denied_submit.error == CommandError::IngressSaturated &&
           denied_submit.ingress_sequence == 0U);
    ring->saturate_normal.store(true, std::memory_order_release);

    // 3. FRAM Normal lane is now saturated: assert 0 heap allocations across all
    // threads for RuntimeViewPublishedEvent, OrderEntrySessionEvent, and
    // CandidateTablePublishedEvent (set_venue_admin) rollbacks!
    const auto prior_hwm = ring->durable_high_water();
    const auto saturated_live_view =
        make_allocation_view(venue_one, instrument, view_gen_one + 10U, Price{99}, md::kMaxDepthLevels, true);
    const auto saturated_failed_view =
        make_allocation_view(venue_one, instrument, view_gen_one + 11U, Price{99}, 1U, false);

    assert(!probe.run("saturated live RuntimeViewPublishedEvent rollback", [&] {
        return runtime.publish(RuntimeViewPublishedEvent{instrument, saturated_live_view});
    }));
    assert(!probe.run("saturated critical RuntimeViewPublishedEvent rollback", [&] {
        return runtime.publish(RuntimeViewPublishedEvent{instrument, saturated_failed_view});
    }));
    assert(!probe.run("saturated Ready OrderEntrySessionEvent rollback", [&] {
        return runtime.publish(OrderEntrySessionEvent{
            venue_one.id, epoch_one + 10U, OrderEntryState::Ready});
    }));
    assert(!probe.run("saturated Degraded OrderEntrySessionEvent rollback", [&] {
        return runtime.publish(OrderEntrySessionEvent{
            venue_one.id, epoch_one + 11U, OrderEntryState::Degraded});
    }));
    const auto denied_admin_down = probe.run("saturated CandidateTablePublishedEvent Down rollback", [&] {
        return runtime.set_venue_admin(venue_two.id, AdminState::Down);
    });
    assert(!denied_admin_down.accepted() &&
           denied_admin_down.error == CommandError::IngressSaturated &&
           denied_admin_down.ingress_sequence == 0U);
    const auto denied_admin_up = probe.run("saturated CandidateTablePublishedEvent Up rollback", [&] {
        return runtime.set_venue_admin(venue_one.id, AdminState::Up);
    });
    assert(!denied_admin_up.accepted() &&
           denied_admin_up.error == CommandError::IngressSaturated &&
           denied_admin_up.ingress_sequence == 0U);
    assert(ring->durable_high_water() == prior_hwm);

    // 4. Reserved Cancel & Reconciliation lanes drain the working order with 0 allocations
    // while FRAM Normal lane remains saturated!
    cancel_remaining(runtime, buffer, resting_intent, probe);
    assert(!probe.run("post-cancel queue drain poll", [&] {
        return runtime.poll_egress_into(buffer);
    }));

    // 5. After Normal-lane pressure clears, all 3 control events commit again with 0 allocations!
    ring->saturate_normal.store(false, std::memory_order_release);
    assert(probe.run("post-recovery CandidateTablePublishedEvent Down", [&] {
        return runtime.set_venue_admin(venue_two.id, AdminState::Down);
    }).accepted());
    assert(probe.run("post-recovery OrderEntrySessionEvent", [&] {
        return runtime.publish(OrderEntrySessionEvent{
            venue_one.id, epoch_one + 1U, OrderEntryState::Ready});
    }));
    const auto compact_view_one =
        make_allocation_view(venue_one, instrument, view_gen_one + 1U, Price{100}, 1U);
    const auto compact_view_two =
        make_allocation_view(venue_two, instrument, view_gen_two + 100U, Price{101}, 1U);
    assert(probe.run("post-recovery RuntimeViewPublishedEvent v2 shrink", [&] {
        return runtime.publish(RuntimeViewPublishedEvent{instrument, compact_view_two});
    }));
    assert(probe.run("post-recovery RuntimeViewPublishedEvent v1", [&] {
        return runtime.publish(RuntimeViewPublishedEvent{instrument, compact_view_one});
    }));

    return probe.passed;
}

struct NonAllocatingReportSink final : IParentReportSink {
    std::atomic<std::size_t> delivered{0U};
    std::atomic<ParentState> latest_state{ParentState::Routing};

    void on_parent_report(const ParentReport& report) override {
        latest_state.store(report.state, std::memory_order_release);
        delivered.fetch_add(1U, std::memory_order_release);
    }
};

bool exercise_active_report_sink() {
    JournalDirectory directory;
    auto parsed = config::ConfigurationLoader::load_yaml_file(SORX_TEST_CONFIG);
    assert(parsed);
    RuntimeConfiguration config;
    config.validated = std::move(*parsed.configuration);
    for (auto& route : config.validated.routes) {
        route.wire_symbol =
            "TEST-EXCHANGE-SYMBOL-LONGER-THAN-SSO-" +
            std::to_string(route.venue.value());
    }
    config.validated.route_critical_hash =
        config::compute_route_critical_hash(config.validated);
    config.validated.route_critical_hash_hex =
        config::sha256_hex(config.validated.route_critical_hash);
    config.journal_path = directory.path / "sink-orders.journal";
    const auto venues = config.validated.venues;
    const auto venue = venues.front().id;
    const auto instrument = config.validated.instruments.front().id;
    auto factory = std::make_shared<mx::MockXFix44WireIdentityFactory>(
        bindings(config.validated));

    constexpr recorder::CommitLogConfiguration verdin{2048, 128, 64, false};
    std::vector<std::byte> medium(
        verdin.capacity * recorder::kRingFramSlotBytes);
    auto storage = std::make_unique<recorder::RingFramCommitLog>(
        medium,
        verdin.cancel_reserved_capacity,
        verdin.reconciliation_reserved_capacity);
    const auto* ring = storage.get();

    SorRuntime runtime(std::move(config), factory, std::move(storage));
    auto buffer = runtime.prepare_egress(venue);
    auto alt_buffer = runtime.prepare_egress(venues.back().id);
    for (const auto& configured : venues) {
        publish_live(
            runtime,
            configured,
            instrument,
            configured.id == venue ? Price{100} : Price{101});
    }
    assert(runtime.complete_recovery());

    NonAllocatingReportSink sink;
    runtime.set_report_sink(sink);
    const std::string preallocated_long_reason{
        "simulated dispatch timeout reason longer than 15-byte SSO cap"};

    Measurements probe{"FRAM-active-report-sink"};
    probe.enabled = true;
    round_trip(runtime, buffer, venue, instrument, ParentOrderId{50}, probe, false, ring);

    // Passive order entering DispatchStarted followed by DispatchTimeoutEvent
    // carrying a >15-byte reason string through QueuedParentReport.
    const ParentOrder passive{
        ParentOrderId{51},
        instrument,
        Side::Buy,
        Quantity{2},
        Price{99},
        RoutingIntent::PassiveGTC,
    };
    assert(probe.run("passive submit with sink", [&] {
        return runtime.submit(passive);
    }).accepted());
    const auto* dispatched = probe.run("passive poll_egress_into", [&] {
        const auto* first = runtime.poll_egress_into(buffer);
        return first != nullptr ? first : runtime.poll_egress_into(alt_buffer);
    });
    assert(dispatched != nullptr);
    const ChildOrderId child_id =
        std::get<DispatchNewEffect>(*dispatched).intent.child;
    probe.enabled = false;
    DispatchTimeoutEvent prepared_timeout{child_id, preallocated_long_reason};
    probe.enabled = true;
    assert(probe.run("long-reason DispatchTimeoutEvent with sink", [&] {
        return runtime.publish(std::move(prepared_timeout));
    }));
    for (std::size_t spin = 0U;
         sink.latest_state.load(std::memory_order_acquire) !=
             ParentState::Suspended &&
         spin < 1'000'000U;
         ++spin) {
        std::this_thread::yield();
    }
    probe.enabled = false;
    runtime.clear_report_sink();
    assert(sink.delivered.load(std::memory_order_acquire) >= 4U);
    assert(sink.latest_state.load(std::memory_order_acquire) ==
           ParentState::Suspended);
    return probe.passed;
}
} // namespace

int main() {
    const bool file_passed = exercise_medium(false);
    const bool fram_passed = exercise_medium(true);
    const bool control_sat_passed = exercise_fram_control_saturation();
    const bool sink_passed = exercise_active_report_sink();
    return file_passed && fram_passed && control_sat_passed && sink_passed
               ? EXIT_SUCCESS
               : EXIT_FAILURE;
}
