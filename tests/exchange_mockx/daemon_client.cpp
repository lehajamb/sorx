#include "sorx/appliance/management_ipc.hpp"
#include "sorx/appliance/sobp_server.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace sorx;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace wire = sorx::protocol::sobp_v1;

using sorx::appliance::ManagementClient;
using sorx::appliance::ManagementInspectSnapshot;
using sorx::appliance::SobpClient;
using sorx::appliance::VenueLiveReadinessSnapshot;
using Depth = std::map<std::int64_t, std::uint64_t>;

constexpr InstrumentId kInstrument{1U};
constexpr std::int64_t kProtectionPrice4 = 1'000'000;  // 100.0000

void require(const bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

[[nodiscard]] std::string label(const VenueId venue) {
    require(venue == VenueId{1U} || venue == VenueId{2U}, "unexpected venue id");
    return venue == VenueId{1U} ? "A" : "B";
}

[[nodiscard]] std::string extract_json_field(
    const std::string& json,
    const std::string_view key) {
    const std::string needle = "\"" + std::string{key} + "\": \"";
    const auto pos = json.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const auto start = pos + needle.size();
    const auto end = json.find('"', start);
    return end == std::string::npos ? std::string{} : json.substr(start, end - start);
}

struct ReadyEndpoints final {
    std::string ingress;
    std::string management;
    std::string account_id;
};

[[nodiscard]] ReadyEndpoints wait_for_ready_file(const fs::path& ready_path) {
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (fs::exists(ready_path)) {
            std::ifstream in(ready_path, std::ios::binary);
            const std::string content{
                std::istreambuf_iterator<char>{in},
                std::istreambuf_iterator<char>{}};
            ReadyEndpoints out{
                extract_json_field(content, "ingress_endpoint"),
                extract_json_field(content, "management_endpoint"),
                extract_json_field(content, "account_id"),
            };
            if (!out.ingress.empty() && !out.management.empty() &&
                !out.account_id.empty()) {
                return out;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error("timeout waiting for sorxd ready file: " + ready_path.string());
}

template <typename Predicate>
ManagementInspectSnapshot wait_for_daemon(
    const ManagementClient& mgmt,
    const std::string& what,
    Predicate&& ready) {
    const auto deadline = std::chrono::steady_clock::now() + 45s;
    ManagementInspectSnapshot latest;
    while (std::chrono::steady_clock::now() < deadline) {
        latest = mgmt.inspect_router();
        require(!latest.status.failed, what + ": sorxd reported failed status");
        for (const auto& va : latest.venue_adapters) {
            require(
                !va.failed_closed,
                what + ": venue " + va.name + " failed closed: " +
                    va.last_error_detail);
        }
        if (ready(latest)) {
            return latest;
        }
        std::this_thread::sleep_for(10ms);
    }
    for (const auto& va : latest.venue_adapters) {
        std::cerr << "TIMEOUT venue=" << va.name
                  << " feed_ready=" << va.feed_ready
                  << " oe_ready=" << va.order_entry_ready
                  << " md_state=" << static_cast<int>(va.adapter_market_data_state)
                  << " oe_state=" << static_cast<int>(va.adapter_order_entry_state)
                  << " error=" << va.last_error_detail << '\n';
    }
    throw std::runtime_error("timeout waiting for " + what);
}

[[nodiscard]] const ForwardingAdjacencySlotSnapshot* find_slot(
    const ManagementInspectSnapshot& snap,
    const VenueId venue) noexcept {
    for (const auto& slot : snap.router.adjacency_slots) {
        if (slot.instrument == kInstrument && slot.venue == venue) {
            return &slot;
        }
    }
    return nullptr;
}

[[nodiscard]] const VenueLiveReadinessSnapshot* find_adapter(
    const ManagementInspectSnapshot& snap,
    const VenueId venue) noexcept {
    for (const auto& va : snap.venue_adapters) {
        if (va.venue == venue) {
            return &va;
        }
    }
    return nullptr;
}

[[nodiscard]] Depth asks_of(const ForwardingAdjacencySlotSnapshot& slot) {
    Depth result;
    const std::size_t count = std::min(slot.ask_count, md::kMaxDepthLevels);
    for (std::size_t i = 0U; i < count; ++i) {
        result.emplace(slot.asks[i].price.units, slot.asks[i].quantity.units);
    }
    return result;
}

void record_book(
    const ForwardingAdjacencySlotSnapshot& slot,
    const char* const phase) {
    require(
        slot.has_book && slot.source_healthy &&
            slot.order_entry_state == OrderEntryState::Ready,
        "missing LIVE book or ready FIX session for " + label(slot.venue));
    std::cout << "FEED venue=" << label(slot.venue) << " phase=" << phase
              << " fix=Ready feed=Live recovery=" << slot.book_recovery_generation
              << " next_sequence=" << slot.book_next_sequence << '\n';
    for (const auto& [price, lots] : asks_of(slot)) {
        std::cout << "BOOK venue=" << label(slot.venue) << " phase=" << phase
                  << " side=ask price4=" << price << " lots=" << lots << '\n';
    }
}

void signal_file(const fs::path& path, const std::uint64_t value) {
    const auto tmp = path.string() + ".tmp";
    std::ofstream out(tmp);
    out << value << '\n';
    out.close();
    require(static_cast<bool>(out), "failed to write " + tmp);
    fs::rename(tmp, path);
}

void execute_ioc(
    const ManagementClient& mgmt,
    SobpClient& sobp,
    std::uint64_t& next_request_id,
    const std::uint64_t parent_id,
    const std::uint64_t lots,
    const std::int64_t limit_price4,
    const std::map<VenueId, std::uint64_t>& expected,
    const std::uint64_t remainder) {
    wire::NewOrderPayload req{};
    req.parent_order_id = parent_id;
    req.instrument_id = kInstrument.value();
    req.side = wire::Side::Buy;
    req.intent = wire::RoutingIntent::AggressiveIoc;
    req.quantity = lots;
    req.limit_price = limit_price4;
    const std::string clord = "SOBP-IOC-" + std::to_string(parent_id);
    require(wire::assign_text(req.client_order_id, clord), "invalid client_order_id");

    const auto ack = sobp.send_new_order(next_request_id++, req);
    require(
        ack.header.message_type == wire::MessageType::DurableAck,
        "sorxd SOBP ingress rejected IOC order " + std::to_string(parent_id));

    const auto target_parent_state =
        remainder != 0U ? ParentState::Canceled : ParentState::Filled;
    const auto target_sobp_status =
        remainder != 0U ? wire::ExecutionStatus::Canceled
                        : wire::ExecutionStatus::Filled;

    bool saw_sobp_terminal = false;
    const auto sobp_deadline = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < sobp_deadline &&
           !saw_sobp_terminal) {
        if (const auto frame = sobp.poll_message(50ms)) {
            if (frame->header.message_type == wire::MessageType::Execution) {
                const auto& ep = std::get<wire::ExecutionPayload>(frame->payload);
                if (ep.parent_order_id == parent_id &&
                    ep.status == target_sobp_status &&
                    ep.cumulative_quantity == lots - remainder &&
                    ep.leaves_quantity == 0U) {
                    saw_sobp_terminal = true;
                }
            }
        }
    }
    require(
        saw_sobp_terminal,
        "missing terminal SOBP v1 Execution report for parent " +
            std::to_string(parent_id));

    const auto snap = wait_for_daemon(
        mgmt,
        "terminal parent " + std::to_string(parent_id),
        [&](const ManagementInspectSnapshot& s) {
            return std::any_of(
                s.router.parents.begin(),
                s.router.parents.end(),
                [&](const ParentSnapshot& p) {
                    return p.order.id == ParentOrderId{parent_id} &&
                           p.state == target_parent_state;
                });
        });

    const auto parent_it = std::find_if(
        snap.router.parents.begin(),
        snap.router.parents.end(),
        [&](const ParentSnapshot& p) {
            return p.order.id == ParentOrderId{parent_id};
        });
    require(parent_it != snap.router.parents.end(), "missing parent in router snapshot");
    const auto& parent = *parent_it;
    require(
        parent.requested_total.units == lots &&
            parent.explicit_remainder.units == remainder &&
            parent.cumulative_filled.units == lots - remainder,
        "terminal parent conservation mismatch");

    std::map<VenueId, std::uint64_t> observed;
    std::uint64_t open_risk = 0U;
    for (const auto& child : snap.router.children) {
        if (child.parent != ParentOrderId{parent_id}) {
            continue;
        }
        require(
            child.state == ChildState::Filled &&
                child.ordered == child.filled &&
                !child.wire_order_id.empty(),
            "child did not fill as dispatched");
        require(
            observed.emplace(child.venue, child.filled.units).second,
            "duplicate venue child");
        open_risk += child.risk_reservation.units;
        std::cout << "CHILD venue=" << label(child.venue)
                  << " id=" << child.id.value()
                  << " parent=" << child.parent.value()
                  << " wire=" << child.wire_order_id
                  << " ordered=" << child.ordered.units
                  << " filled=" << child.filled.units
                  << " risk=" << child.risk_reservation.units
                  << " state=Filled\n";
    }
    require(
        observed == expected && open_risk == 0U &&
            parent.children.size() == expected.size(),
        "terminal per-venue quantities or open risk mismatch");
    std::cout << "PARENT id=" << parent_id
              << " requested=" << parent.requested_total.units
              << " filled=" << parent.cumulative_filled.units
              << " remainder=" << remainder
              << " open_risk=" << open_risk
              << " state=" << (remainder != 0U ? "Canceled" : "Filled")
              << '\n';
}

[[nodiscard]] ManagementInspectSnapshot wait_initial_books(
    const ManagementClient& mgmt,
    const std::uint32_t venue_count) {
    return wait_for_daemon(
        mgmt,
        "Ready sorxd appliance, FIX logons, and seeded LIVE ITCH books",
        [&](const ManagementInspectSnapshot& s) {
            if (s.status.appliance_status != wire::ApplianceStatus::Ready ||
                s.status.recovery_pending || !s.status.routing_enabled) {
                return false;
            }
            for (std::uint32_t i = 1U; i <= venue_count; ++i) {
                const VenueId vid{i};
                const auto* va = find_adapter(s, vid);
                const auto* slot = find_slot(s, vid);
                if (va == nullptr || slot == nullptr || !va->feed_ready ||
                    !va->order_entry_ready || !slot->has_book ||
                    !slot->source_healthy) {
                    return false;
                }
                const Depth expected =
                    vid == VenueId{1U}
                        ? Depth{{1'000'000, 2U}, {1'020'000, 9U}}
                        : Depth{{990'000, 3U}, {1'000'000, 1U}};
                if (slot->bid_count != 0U || asks_of(*slot) != expected) {
                    return false;
                }
            }
            return true;
        });
}

void run_gap_case(
    const ManagementClient& mgmt,
    SobpClient& sobp,
    std::uint64_t& next_request_id,
    const ManagementInspectSnapshot& initial,
    const fs::path& dir) {
    const auto* before_a = find_slot(initial, VenueId{1U});
    require(before_a != nullptr, "missing initial Venue A slot");
    const std::uint64_t before_gen = before_a->adjacency_generation;
    const std::uint64_t before_recovery = before_a->book_recovery_generation;
    const std::uint64_t before_next_seq = before_a->book_next_sequence;

    const auto controls = dir / "gap-control";
    fs::create_directories(controls);
    signal_file(controls / "arm", before_next_seq);

    const auto withdrawn = wait_for_daemon(
        mgmt,
        "Venue A feed withdrawal during MoldUDP64 gap",
        [&](const ManagementInspectSnapshot& s) {
            const auto* va = find_adapter(s, VenueId{1U});
            const auto* slot_a = find_slot(s, VenueId{1U});
            return va != nullptr && slot_a != nullptr &&
                   slot_a->adjacency_generation > before_gen &&
                   !va->feed_ready && !slot_a->has_book &&
                   va->order_entry_ready;
        });

    const auto* slot_b_withdrawn = find_slot(withdrawn, VenueId{2U});
    require(slot_b_withdrawn != nullptr, "missing Venue B slot during withdrawal");
    record_book(*slot_b_withdrawn, "withdrawal");
    std::cout << "GAP phase=withdrawal venue=A eligible=0\n";

    wait_for_daemon(
        mgmt,
        "fresh Venue A GLIMPSE request held by gap_relay",
        [&](const ManagementInspectSnapshot&) {
            return fs::exists(controls / "held");
        });

    execute_ioc(
        mgmt,
        sobp,
        next_request_id,
        1U,
        6U,
        kProtectionPrice4,
        {{VenueId{2U}, 4U}},
        2U);
    signal_file(controls / "release", 1U);

    const auto recovered = wait_for_daemon(
        mgmt,
        "fresh Venue A GLIMPSE spin and Venue B execution drain on ITCH",
        [&](const ManagementInspectSnapshot& s) {
            const auto* va = find_adapter(s, VenueId{1U});
            const auto* vb = find_adapter(s, VenueId{2U});
            const auto* slot_a = find_slot(s, VenueId{1U});
            const auto* slot_b = find_slot(s, VenueId{2U});
            if (va == nullptr || vb == nullptr || slot_a == nullptr ||
                slot_b == nullptr || !va->feed_ready || !vb->feed_ready ||
                !slot_a->has_book || !slot_b->has_book) {
                return false;
            }
            return slot_a->book_recovery_generation > before_recovery &&
                   slot_a->book_next_sequence > before_next_seq &&
                   asks_of(*slot_a) ==
                       Depth{
                           {1'000'000, 2U},
                           {1'020'000, 9U},
                           {1'040'000, 1U},
                           {1'050'000, 1U},
                       } &&
                   asks_of(*slot_b).empty();
        });

    record_book(*find_slot(recovered, VenueId{1U}), "recovered");
    execute_ioc(
        mgmt,
        sobp,
        next_request_id,
        2U,
        1U,
        kProtectionPrice4,
        {{VenueId{1U}, 1U}},
        0U);
}

void run_standard_case(const std::string& scenario, const fs::path& dir) {
    const fs::path ready_path = dir / "ready.json";
    const auto endpoints = wait_for_ready_file(ready_path);
    ManagementClient mgmt(endpoints.management, 10s);
    const std::uint32_t venue_count = scenario == "a" ? 1U : 2U;
    const auto initial = wait_initial_books(mgmt, venue_count);
    for (std::uint32_t i = 1U; i <= venue_count; ++i) {
        record_book(*find_slot(initial, VenueId{i}), "initial");
    }

    SobpClient sobp(endpoints.ingress, 1U, 10s);
    sobp.connect_and_logon(endpoints.account_id);
    std::uint64_t next_request_id = 1U;

    if (scenario == "gap") {
        run_gap_case(mgmt, sobp, next_request_id, initial, dir);
    } else if (scenario == "a") {
        execute_ioc(
            mgmt,
            sobp,
            next_request_id,
            1U,
            2U,
            kProtectionPrice4,
            {{VenueId{1U}, 2U}},
            0U);
    } else {
        execute_ioc(
            mgmt,
            sobp,
            next_request_id,
            1U,
            7U,
            kProtectionPrice4,
            {{VenueId{1U}, 2U}, {VenueId{2U}, 4U}},
            1U);
    }
    sobp.close();
    mgmt.request_shutdown();
}

void run_lifecycle_phase1(const fs::path& dir) {
    const auto endpoints = wait_for_ready_file(dir / "ready.json");
    ManagementClient mgmt(endpoints.management, 10s);
    const auto initial = wait_initial_books(mgmt, 2U);
    for (std::uint32_t i = 1U; i <= 2U; ++i) {
        record_book(*find_slot(initial, VenueId{i}), "initial");
    }

    SobpClient sobp(endpoints.ingress, 10U, 10s);
    sobp.connect_and_logon(endpoints.account_id);
    std::uint64_t next_request_id = 1U;

    // 1. Two-venue split IOC order across B (4 lots) and A (2 lots).
    execute_ioc(
        mgmt,
        sobp,
        next_request_id,
        1U,
        7U,
        kProtectionPrice4,
        {{VenueId{1U}, 2U}, {VenueId{2U}, 4U}},
        1U);

    // 2. Rest passive GTC order (2 lots @ 95.0000 = 950'000) on the live book.
    wire::NewOrderPayload passive{};
    passive.parent_order_id = 2U;
    passive.instrument_id = kInstrument.value();
    passive.side = wire::Side::Buy;
    passive.intent = wire::RoutingIntent::PassiveGtc;
    passive.quantity = 2U;
    passive.limit_price = 950'000;
    require(
        wire::assign_text(passive.client_order_id, "SOBP-GTC-2"),
        "invalid passive client_order_id");
    const auto gtc_ack = sobp.send_new_order(next_request_id++, passive);
    require(
        gtc_ack.header.message_type == wire::MessageType::DurableAck,
        "sorxd rejected passive GTC order");

    wait_for_daemon(
        mgmt,
        "passive GTC child acknowledged Working on exchange",
        [](const ManagementInspectSnapshot& s) {
            return std::any_of(
                s.router.children.begin(),
                s.router.children.end(),
                [](const ChildSnapshot& c) {
                    return c.parent == ParentOrderId{2U} &&
                           c.state == ChildState::Working;
                });
        });

    // 3. Persist administrative withdrawal of Venue B via SRXM management plane.
    const auto admin_res = mgmt.set_venue_admin(VenueId{2U}, AdminState::Down);
    require(admin_res.receipt.accepted(), "set_venue_admin(B, Down) rejected");

    // 4. Submit CancelOrder for passive GTC parent 2 and verify clean cancel +
    //    orderly shutdown (draining any pending cancel and flushing checkpoint).
    wire::CancelOrderPayload cancel{};
    cancel.parent_order_id = 2U;
    require(
        wire::assign_text(cancel.client_order_id, "SOBP-CXL-2"),
        "invalid cancel client_order_id");
    const auto cxl_ack = sobp.send_cancel_order(next_request_id++, cancel);
    require(
        cxl_ack.header.message_type == wire::MessageType::DurableAck,
        "sorxd rejected cancel for passive GTC order");

    bool saw_canceled = false;
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (std::chrono::steady_clock::now() < deadline && !saw_canceled) {
        if (const auto frame = sobp.poll_message(50ms)) {
            if (frame->header.message_type == wire::MessageType::Execution) {
                const auto& ep = std::get<wire::ExecutionPayload>(frame->payload);
                if (ep.parent_order_id == 2U &&
                    ep.status == wire::ExecutionStatus::Canceled &&
                    ep.leaves_quantity == 0U) {
                    saw_canceled = true;
                }
            }
        }
    }
    require(saw_canceled, "missing SOBP Canceled report for passive GTC order");
    sobp.close();

    std::cout << "LIFECYCLE phase=1 passive_parent=2 state=Canceled venue_b_admin=Down\n";
    mgmt.request_shutdown();
}

void run_lifecycle_phase2(const fs::path& dir) {
    const auto endpoints = wait_for_ready_file(dir / "ready.json");
    ManagementClient mgmt(endpoints.management, 10s);

    const auto recovered = wait_for_daemon(
        mgmt,
        "restarted sorxd Ready after journal + QuickFIX FileStore recovery",
        [](const ManagementInspectSnapshot& s) {
            if (s.status.appliance_status != wire::ApplianceStatus::Ready ||
                s.status.recovery_pending || !s.status.routing_enabled) {
                return false;
            }
            const auto* va = find_adapter(s, VenueId{1U});
            const auto* vb = find_adapter(s, VenueId{2U});
            const auto* slot_a = find_slot(s, VenueId{1U});
            return va != nullptr && vb != nullptr && slot_a != nullptr &&
                   va->feed_ready && va->order_entry_ready &&
                   vb->feed_ready && vb->order_entry_ready &&
                   slot_a->has_book &&
                   asks_of(*slot_a) == Depth{{1'020'000, 9U}};
        });

    // Verify durable RIB admin state & ingress sequence survived process restart!
    require(
        recovered.status.last_ingress_sequence >= 4U,
        "restarted sorxd lost durable ingress sequence");
    require(
        recovered.router.venues.size() == 2U &&
            recovered.router.venues[1].active_rib_admin_state ==
                AdminState::Down,
        "restarted sorxd did not preserve journaled Venue B AdminState::Down");

    const auto up_res = mgmt.set_venue_admin(VenueId{2U}, AdminState::Up);
    require(up_res.receipt.accepted(), "set_venue_admin(B, Up) rejected");

    SobpClient sobp(endpoints.ingress, 20U, 10s);
    sobp.connect_and_logon(endpoints.account_id);
    std::uint64_t next_request_id = 1U;

    // Route post-restart IOC order (1 lot @ 102.0000 = 1'020'000) -> Venue A.
    execute_ioc(
        mgmt,
        sobp,
        next_request_id,
        3U,
        1U,
        1'020'000,
        {{VenueId{1U}, 1U}},
        0U);
    sobp.close();

    std::cout << "LIFECYCLE phase=2 post_restart_parent=3 state=Filled open_risk=0\n";
    mgmt.request_shutdown();
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(
            argc == 3,
            "usage: sorx_exchange_daemon_client <a|split|gap|lifecycle-phase1|lifecycle-phase2> <run-dir>");
        std::cout << std::unitbuf;
        const std::string mode{argv[1]};
        const fs::path dir = fs::absolute(argv[2]);
        if (mode == "a" || mode == "split" || mode == "gap") {
            run_standard_case(mode, dir);
        } else if (mode == "lifecycle-phase1") {
            run_lifecycle_phase1(dir);
        } else if (mode == "lifecycle-phase2") {
            run_lifecycle_phase2(dir);
        } else {
            throw std::runtime_error("unknown mode: " + mode);
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
