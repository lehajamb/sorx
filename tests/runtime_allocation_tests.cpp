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

void* operator new(std::size_t size) {
    count_allocation();
    if (void* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc{};
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

void* operator new(std::size_t size, std::align_val_t align) {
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
void* operator new[](std::size_t size, std::align_val_t align) { return ::operator new(size, align); }
void operator delete(void* memory, std::align_val_t) noexcept { free_aligned(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { free_aligned(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { free_aligned(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { free_aligned(memory); }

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
} // namespace

int main() {
    const bool file_passed = exercise_medium(false);
    const bool fram_passed = exercise_medium(true);
    return file_passed && fram_passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
