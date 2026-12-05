#include "sorx/adapters/mockx_venue_runtime.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace sorx;
using namespace sorx::adapters;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

constexpr InstrumentId instrument{1};
constexpr Price protection{1'000'000};  // Native ITCH Price(4), 100.00.
constexpr std::string_view symbol = "BTC-USDT";
const mockx::MockXFix44Config fix_profile{4, 3, 32, "SX"};
using Venues = std::vector<std::unique_ptr<MockXVenueRuntime>>;
using Depth = std::map<std::int64_t, std::uint64_t>;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

std::string label(VenueId venue) {
    require(venue == VenueId{1} || venue == VenueId{2}, "unexpected venue id");
    return venue == VenueId{1} ? "A" : "B";
}

RuntimeConfiguration configuration(const fs::path& dir, std::uint32_t count) {
    RuntimeConfiguration cfg;
    cfg.journal_path = dir / "sorx.journal";
    cfg.checkpoint_path = dir / "sorx.checkpoint";
    require(!fs::exists(cfg.journal_path) && !fs::exists(cfg.checkpoint_path),
            "each exchange run requires a fresh journal and checkpoint");
    auto& v = cfg.validated;
    v.schema_version = 1;
    v.account_id = "sor-demo";
    v.ingress_capacity = 1024;
    v.core.maximum_aggressive_venues = count;
    const auto risk = InstrumentRiskLimit::permissive(instrument);
    v.instruments.push_back({instrument, std::string(symbol), risk});
    v.core.algorithms.push_back({risk.instrument, RoutingAlgorithm::PricePriority});
    v.core.risk.instruments.push_back(risk);
    for (std::uint32_t i = 1; i <= count; ++i) {
        const VenueId id{i};
        const auto key = label(id);
        const auto vrisk = VenueRiskLimit::permissive(id);
        v.core.risk.venues.push_back(vrisk);
        v.venues.push_back({
            id, key, AdminState::Up, vrisk, 1024, 1024, 64, 64,
            ChannelId{i}, ProfileId{1}, ProfileId{2}, "MockXITCH",
            "M" + key, "MockXFix44Price4Qty3", "SOR_" + key + "->MOCKX_" + key,
            "FIX44.xml", "SOR_" + key, "MOCKX_" + key, {}, {}, {},
        });
        const auto identity = *RationalConversion::create(1, 1);
        v.routes.push_back({
            id, instrument, key, std::string(symbol), std::string(symbol),
            identity, identity, {true, true}, Quantity{100}, i, i, 1,
            AdminState::Up,
        });
    }
    v.route_critical_hash = config::compute_route_critical_hash(v);
    v.route_critical_hash_hex = config::sha256_hex(v.route_critical_hash);
    return cfg;
}

std::shared_ptr<const WireIdentityFactory> identities(
        const std::vector<config::VenueConfiguration>& venues) {
    std::vector<mockx::MockXFix44WireIdentityBinding> bindings;
    for (const auto& v : venues) {
        bindings.push_back({{v.id, v.order_entry_profile_id, v.order_entry_profile,
                             v.order_entry_session_identity, v.dictionary_identity,
                             v.sender_comp_id, v.target_comp_id}, fix_profile});
    }
    return std::make_shared<mockx::MockXFix44WireIdentityFactory>(std::move(bindings));
}

MockXVenueRuntimeConfig connections(const config::VenueConfiguration& v,
                                    const fs::path& dir) {
    MockXVenueRuntimeConfig cfg;
    const auto key = label(v.id);
    cfg.order_entry = {v.id, v.id.value(), dir / (key + ".cfg"),
                       {"FIX.4.4", v.sender_comp_id, v.target_comp_id, {}}, fix_profile};
    auto& md = cfg.market_data;
    md.adapter.feed.venue = v.id;
    md.adapter.feed.channel = v.market_data_channel_id;
    md.adapter.feed.profile = v.market_data_profile_id;
    md.adapter.instruments.push_back({1, std::string(symbol), instrument});
    std::ifstream in(dir / (key + ".md"));
    require(static_cast<bool>(in >> md.udp.port >> md.glimpse.host >> md.glimpse.port
                                 >> md.glimpse.password) && md.udp.port && md.glimpse.port,
            "invalid fixture endpoints for " + key);
    return cfg;
}

template <typename Predicate>
void wait_for(const Venues& venues, const std::string& what, Predicate&& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 40s;
    do {
        for (const auto& venue : venues)
            require(!venue->failed(), what + ": " + venue->last_error_detail());
        if (ready()) return;
        std::this_thread::sleep_for(10ms);
    } while (std::chrono::steady_clock::now() < deadline);
    for (const auto& venue : venues) {
        const auto v = venue->adjacency_view();
        std::cerr << "TIMEOUT venue=" << label(v->venue)
                  << " feed_ready=" << v->feed_ready << " oe_ready=" << v->order_entry_ready
                  << " md_state=" << static_cast<int>(v->market_data_state)
                  << " error=" << venue->last_error_detail() << '\n';
    }
    throw std::runtime_error("timeout waiting for " + what);
}

const md::BookView& live_book(const MockXVenueAdjacencyView& view) {
    require(view.feed_ready && view.order_entry_ready && view.candidates.size() == 1
                && view.candidates.front().book.has_value(),
            "missing LIVE book or ready FIX session for " + label(view.venue));
    return *view.candidates.front().book;
}

Depth asks(const md::BookView& book) {
    Depth result;
    for (std::size_t i = 0; i < book.ask_count; ++i)
        result.emplace(book.asks[i].price.units, book.asks[i].quantity.units);
    return result;
}

void record_book(const md::BookView& book, const char* phase) {
    std::cout << "FEED venue=" << label(book.venue) << " phase=" << phase
              << " fix=Ready feed=Live recovery=" << book.recovery_generation
              << " next_sequence=" << book.next_sequence << '\n';
    for (const auto& [price, lots] : asks(book))
        std::cout << "BOOK venue=" << label(book.venue) << " phase=" << phase
                  << " side=ask price4=" << price << " lots=" << lots << '\n';
}

ParentOrder order(std::uint64_t id, std::uint64_t lots) {
    return {ParentOrderId{id}, instrument, Side::Buy, Quantity{lots}, protection,
            RoutingIntent::AggressiveIOC};
}

void execute(SorRuntime& runtime, const Venues& venues, const ParentOrder& request,
             const std::map<VenueId, std::uint64_t>& expected, std::uint64_t remainder) {
    const auto trace = runtime.trace(request);
    std::cout << "TRACE parent=" << request.id.value() << " allocated=" << trace.decision.allocated.units
              << " remainder=" << trace.decision.remainder.units
              << " hard_rejection=" << static_cast<int>(trace.hard_rejection)
              << " route_rejection=" << static_cast<int>(trace.decision.reject_reason) << '\n';
    for (const auto& excluded : trace.decision.exclusions)
        std::cout << "EXCLUDED parent=" << request.id.value() << " venue=" << label(excluded.venue)
                  << " reason=" << static_cast<int>(excluded.reason) << '\n';
    require(trace.hard_risk_accepted && trace.decision.accepted()
                && trace.decision.remainder.units == remainder, "unexpected pretrade allocation");
    std::map<VenueId, std::uint64_t> planned;
    for (const auto& child : trace.decision.allocations)
        planned[child.venue] += child.quantity.units;
    require(planned == expected, "pretrade per-venue allocation mismatch");
    const auto receipt = runtime.submit(request);
    require(receipt.accepted(), "runtime rejected parent: " + std::to_string(static_cast<int>(receipt.error)));
    SorSnapshot snapshot;
    const auto target = remainder ? ParentState::Canceled : ParentState::Filled;
    try {
        wait_for(venues, "terminal parent " + std::to_string(request.id.value()), [&] {
            snapshot = runtime.inspect();
            return std::any_of(snapshot.parents.begin(), snapshot.parents.end(), [&](const auto& p) {
                return p.order.id == request.id && p.state == target;
            });
        });
    } catch (const std::exception&) {
        for (const auto& child : snapshot.children)
            std::cerr << "PENDING_CHILD venue=" << label(child.venue) << " wire=" << child.wire_order_id
                      << " filled=" << child.filled.units << " risk=" << child.risk_reservation.units
                      << " state=" << static_cast<int>(child.state) << '\n';
        throw;
    }
    const auto& parent = *std::find_if(snapshot.parents.begin(), snapshot.parents.end(),
        [&](const auto& p) { return p.order.id == request.id; });
    require(parent.requested_total == request.quantity && parent.explicit_remainder.units == remainder
                && parent.cumulative_filled.units == request.quantity.units - remainder,
            "terminal parent conservation mismatch");
    std::map<VenueId, std::uint64_t> observed;
    std::uint64_t open_risk = 0;
    for (const auto& child : snapshot.children) {
        if (child.parent != request.id) continue;
        require(child.state == ChildState::Filled && child.ordered == child.filled
                    && !child.wire_order_id.empty(), "child did not fill as dispatched");
        require(observed.emplace(child.venue, child.filled.units).second, "duplicate venue child");
        open_risk += child.risk_reservation.units;
        std::cout << "CHILD venue=" << label(child.venue) << " id=" << child.id.value()
                  << " parent=" << child.parent.value() << " wire=" << child.wire_order_id
                  << " ordered=" << child.ordered.units << " filled=" << child.filled.units
                  << " risk=" << child.risk_reservation.units << " state=Filled\n";
    }
    require(observed == expected && open_risk == 0 && parent.children.size() == expected.size(),
            "terminal per-venue quantities or open risk mismatch");
    std::cout << "PARENT id=" << request.id.value() << " requested=" << parent.requested_total.units
              << " filled=" << parent.cumulative_filled.units << " remainder=" << remainder
              << " open_risk=" << open_risk << " state=" << (remainder ? "Canceled" : "Filled") << '\n';
}

void signal(const fs::path& path, std::uint64_t value) {
    const auto tmp = path.string() + ".tmp";
    std::ofstream out(tmp);
    out << value << '\n';
    out.close();
    require(static_cast<bool>(out), "failed to write " + tmp);
    fs::rename(tmp, path);
}

void gap_case(SorRuntime& runtime, const Venues& venues, const fs::path& dir) {
    const auto before = venues[0]->adjacency_view();
    const auto& book = live_book(*before);
    const auto controls = dir / "gap-control";
    fs::create_directories(controls);
    signal(controls / "arm", book.next_sequence);
    wait_for(venues, "venue A withdrawal", [&] {
        const auto a = venues[0]->adjacency_view();
        return a->generation > before->generation && !a->feed_ready &&
               !a->candidates.front().book && a->order_entry_ready;
    });
    const auto request = order(1, 6);
    const auto withdrawn = runtime.trace(request);
    require(std::any_of(withdrawn.decision.exclusions.begin(), withdrawn.decision.exclusions.end(),
                        [](const auto& excluded) { return excluded.venue == VenueId{1}; }),
            "A missing from routing exclusions during feed gap");
    record_book(live_book(*venues[1]->adjacency_view()), "withdrawal");
    std::cout << "GAP phase=withdrawal venue=A eligible=0\n";
    wait_for(venues, "fresh A GLIMPSE request held by relay", [&] {
        return fs::exists(controls / "held");
    });
    execute(runtime, venues, request, {{VenueId{2}, 4}}, 2);
    signal(controls / "release", 1);
    wait_for(venues, "fresh A snapshot and B executions on feed", [&] {
        const auto a = venues[0]->adjacency_view();
        const auto b = venues[1]->adjacency_view();
        if (!a->feed_ready || !b->feed_ready) return false;
        const auto& fresh = live_book(*a);
        return fresh.recovery_generation > book.recovery_generation &&
               fresh.next_sequence > book.next_sequence &&
               asks(fresh) == Depth{{1'000'000, 2}, {1'020'000, 9}, {1'040'000, 1}, {1'050'000, 1}} &&
               asks(live_book(*b)).empty();
    });
    record_book(live_book(*venues[0]->adjacency_view()), "recovered");
    execute(runtime, venues, order(2, 1), {{VenueId{1}, 1}}, 0);
}

void run(const std::string& scenario, const fs::path& dir) {
    require(scenario == "a" || scenario == "split" || scenario == "gap", "unknown scenario");
    auto cfg = configuration(dir, scenario == "a" ? 1 : 2);
    const auto definitions = cfg.validated.venues;
    SorRuntime runtime(std::move(cfg), identities(definitions));
    Venues venues;
    for (const auto& v : definitions)
        venues.push_back(std::make_unique<MockXVenueRuntime>(runtime, connections(v, dir)));
    for (auto& v : venues) {
        if (!v->start()) throw std::runtime_error("venue startup failed: " + v->last_error_detail());
    }
    wait_for(venues, "live books, FIX logons and global recovery", [&] {
        return !runtime.recovery_pending() && std::all_of(venues.begin(), venues.end(), [](const auto& venue) {
            const auto view = venue->adjacency_view();
            return view->feed_ready && view->order_entry_ready;
        });
    });
    for (const auto& venue : venues) {
        const auto view = venue->adjacency_view();
        const auto& book = live_book(*view);
        record_book(book, "initial");
        const Depth expected = book.venue == VenueId{1} ? Depth{{1'000'000, 2}, {1'020'000, 9}}
                                                       : Depth{{990'000, 3}, {1'000'000, 1}};
        require(book.bid_count == 0 && asks(book) == expected, "initial seeded depth mismatch");
    }
    if (scenario == "gap") gap_case(runtime, venues, dir);
    else if (scenario == "a") execute(runtime, venues, order(1, 2), {{VenueId{1}, 2}}, 0);
    else execute(runtime, venues, order(1, 7), {{VenueId{1}, 2}, {VenueId{2}, 4}}, 1);
    for (auto& venue : venues) venue->stop();
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 3, "usage: sorx_exchange_runner <a|split|gap> <run-dir>");
        std::cout << std::unitbuf;
        run(argv[1], fs::absolute(argv[2]));
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
