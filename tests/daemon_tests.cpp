#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/appliance/daemon.hpp"
#include "sorx/appliance/host_tuning.hpp"
#include "sorx/appliance/management_ipc.hpp"
#include "sorx/appliance/sobp_server.hpp"
#include "sorx/config.hpp"
#include "sorx/recorder/flight_recorder.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef SORX_DAEMON_EXECUTABLE
#error "SORX_DAEMON_EXECUTABLE must point to the compiled sorxd binary"
#endif

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace wire = sorx::protocol::sobp_v1;
namespace mx = sorx::adapters::mockx;

using sorx::AdminState;
using sorx::ChildOrderId;
using sorx::ChildState;
using sorx::InstrumentId;
using sorx::InstrumentState;
using sorx::MarketDataState;
using sorx::OrderEntryState;
using sorx::ParentOrder;
using sorx::ParentOrderId;
using sorx::ParentState;
using sorx::Price;
using sorx::Quantity;
using sorx::RoutingAlgorithm;
using sorx::RoutingIntent;
using sorx::Side;
using sorx::SorRuntime;
using sorx::VenueId;
using sorx::appliance::DaemonOptions;
using sorx::appliance::DaemonOrderEntrySendOutcome;
using sorx::appliance::DaemonOrderEntryTestTransport;
using sorx::appliance::DaemonStartupError;
using sorx::appliance::DaemonVenueTestSeams;
using sorx::appliance::ManagementClient;
using sorx::appliance::SobpClient;
using sorx::appliance::SorDaemon;

[[nodiscard]] std::uint64_t current_pid() noexcept {
#ifdef _WIN32
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

class TempDir final {
public:
    explicit TempDir(const std::string_view label) {
        static std::atomic<std::uint64_t> counter{0U};
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = fs::temp_directory_path() /
                ("sorx-daemon-" + std::string{label} + "-" +
                 std::to_string(current_pid()) + "-" + std::to_string(stamp) +
                 "-" + std::to_string(counter.fetch_add(1U)));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    [[nodiscard]] const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

template <typename Predicate>
void wait_until(
    Predicate&& predicate,
    const std::chrono::milliseconds timeout = 5'000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

[[nodiscard]] std::string make_daemon_yaml(
    const fs::path& dir,
    const bool with_commit_log = false,
    const bool with_unassigned_inst = false,
    const bool with_live_oe_endpoint = false) {
    const std::string state_dir = (dir / "state").generic_string();
    const std::string journal = (dir / "state" / "orders.journal").generic_string();
    const std::string checkpoint =
        (dir / "state" / "orders.checkpoint").generic_string();
    const std::string commit_log =
        (dir / "state" / "commit.wal").generic_string();

    std::string yaml =
        "sorx_version: 1\n"
        "device_id: SORX-DAEMON-TEST\n"
        "account_id: ACCOUNT-DAEMON\n"
        "maximum_aggressive_venues: 2\n"
        "maximum_active_parents: 32\n"
        "execution_dedup_capacity: 512\n"
        "completed_child_capacity: 128\n"
        "completed_parent_capacity: 128\n"
        "ingress_capacity: 256\n"
        "risk_generation: 1\n\n"
        "persistence:\n"
        "  journal_path: " +
        journal +
        "\n"
        "  checkpoint_path: " +
        checkpoint + "\n";
    if (with_commit_log) {
        yaml += "  commit_log_path: " + commit_log + "\n";
    }
    yaml +=
        "  commit_log_slots: 2048\n"
        "  cancel_reserved_slots: 64\n"
        "  reconciliation_reserved_slots: 32\n\n"
        "daemon:\n"
        "  ingress_listen: 127.0.0.1:0\n"
        "  management_listen: 127.0.0.1:0\n"
        "  state_directory: " +
        state_dir +
        "\n"
        "  coordinator_cpu: 1023\n"
        "  io_cpu: 1023\n"
        "  socket_busy_poll_us: 50\n"
        "  shutdown_drain_timeout_ms: 1500\n\n"
        "instruments:\n"
        "  - id: 1\n"
        "    symbol: ALPHA\n"
        "    algorithm: price_priority\n"
        "    allowed: true\n"
        "    maximum_parent_quantity: 1000\n"
        "    maximum_child_quantity: 1000\n"
        "    maximum_parent_notional: 10000000\n"
        "    maximum_child_notional: 10000000\n"
        "    minimum_price: 1\n"
        "    maximum_price: 10000\n"
        "    maximum_open_parents: 32\n"
        "    maximum_open_children: 64\n"
        "    maximum_gross_outstanding: 10000\n";
    if (with_unassigned_inst) {
        yaml +=
            "  - id: 2\n"
            "    symbol: UNASSIGNED\n"
            "    allowed: true\n"
            "    maximum_parent_quantity: 1000\n"
            "    maximum_child_quantity: 1000\n"
            "    maximum_parent_notional: 10000000\n"
            "    maximum_child_notional: 10000000\n"
            "    minimum_price: 1\n"
            "    maximum_price: 10000\n"
            "    maximum_open_parents: 32\n"
            "    maximum_open_children: 64\n"
            "    maximum_gross_outstanding: 10000\n";
    }
    yaml +=
        "\nvenues:\n"
        "  - id: 1\n"
        "    name: VENUE-A\n"
        "    admin_state: UP\n"
        "    risk_allowed: true\n"
        "    maximum_outstanding: 5000\n"
        "    market_data_ingress_capacity: 128\n"
        "    order_entry_ingress_capacity: 128\n"
        "    cancel_egress_capacity: 16\n"
        "    normal_egress_capacity: 32\n"
        "    market_data_channel_id: 101\n"
        "    market_data_profile_id: 201\n"
        "    order_entry_profile_id: 301\n"
        "    market_data_profile: MockXItchV1\n"
        "    market_data_session: MD-A\n"
        "    order_entry_profile: MockXFix44V1\n"
        "    order_entry_session: FIX-A\n"
        "    dictionary_identity: FIX44-MOCKX-2026\n"
        "    sender_comp_id: SORX-A\n"
        "    target_comp_id: VENUE-A\n";
    if (with_live_oe_endpoint) {
        yaml += "    order_entry_endpoint: 127.0.0.1:19991\n";
    }
    yaml +=
        "  - id: 2\n"
        "    name: VENUE-B\n"
        "    admin_state: UP\n"
        "    risk_allowed: true\n"
        "    maximum_outstanding: 5000\n"
        "    market_data_ingress_capacity: 128\n"
        "    order_entry_ingress_capacity: 128\n"
        "    cancel_egress_capacity: 16\n"
        "    normal_egress_capacity: 32\n"
        "    market_data_channel_id: 102\n"
        "    market_data_profile_id: 201\n"
        "    order_entry_profile_id: 301\n"
        "    market_data_profile: MockXItchV1\n"
        "    market_data_session: MD-B\n"
        "    order_entry_profile: MockXFix44V1\n"
        "    order_entry_session: FIX-B\n"
        "    dictionary_identity: FIX44-MOCKX-2026\n"
        "    sender_comp_id: SORX-B\n"
        "    target_comp_id: VENUE-B\n\n"
        "routes:\n"
        "  - instrument_id: 1\n"
        "    venue_id: 1\n"
        "    wire_symbol: ALPHA-A\n"
        "    price_numerator: 1\n"
        "    price_denominator: 1\n"
        "    quantity_numerator: 1\n"
        "    quantity_denominator: 1\n"
        "    aggressive_ioc: true\n"
        "    passive_gtc: true\n"
        "    allocation_cap: 1000\n"
        "    aggressive_priority: 1\n"
        "    passive_priority: 2\n"
        "    configured_latency_ns: 100\n"
        "  - instrument_id: 1\n"
        "    venue_id: 2\n"
        "    wire_symbol: ALPHA-B\n"
        "    price_numerator: 1\n"
        "    price_denominator: 1\n"
        "    quantity_numerator: 1\n"
        "    quantity_denominator: 1\n"
        "    aggressive_ioc: true\n"
        "    passive_gtc: true\n"
        "    allocation_cap: 1000\n"
        "    aggressive_priority: 2\n"
        "    passive_priority: 1\n"
        "    configured_latency_ns: 200\n";
    if (with_unassigned_inst) {
        yaml +=
            "  - instrument_id: 2\n"
            "    venue_id: 1\n"
            "    wire_symbol: UNASSIGNED-A\n"
            "    price_numerator: 1\n"
            "    price_denominator: 1\n"
            "    quantity_numerator: 1\n"
            "    quantity_denominator: 1\n"
            "    aggressive_ioc: true\n"
            "    passive_gtc: true\n"
            "    allocation_cap: 1000\n"
            "    aggressive_priority: 1\n"
            "    passive_priority: 1\n"
            "    configured_latency_ns: 100\n";
    }
    return yaml;
}

[[nodiscard]] sorx::config::ValidatedConfiguration parse_cfg(
    const std::string& yaml) {
    const auto res = sorx::config::ConfigurationLoader::parse_yaml(yaml);
    assert(res && res.configuration.has_value());
    return *res.configuration;
}

[[nodiscard]] const std::string& fix_tag(
    const mx::FixMessage& msg,
    const int tag) {
    const auto it = std::find_if(
        msg.fields.begin(), msg.fields.end(), [tag](const mx::FixField& f) {
            return f.tag == tag;
        });
    assert(it != msg.fields.end());
    return it->value;
}

struct CapturedVenue final {
    mutable std::mutex mutex;
    std::vector<mx::FixMessage> outbound;
    std::atomic<bool> allow_egress{true};
    bool started{};

    [[nodiscard]] DaemonVenueTestSeams seams() {
        DaemonVenueTestSeams s;
        s.disable_native_market_data = true;
        s.permit_egress = [this] {
            return allow_egress.load(std::memory_order_acquire);
        };
        DaemonOrderEntryTestTransport tx;
        tx.start = [this](std::string&) {
            std::lock_guard lock(mutex);
            started = true;
            return true;
        };
        tx.stop = [this]() {
            std::lock_guard lock(mutex);
            started = false;
        };
        tx.send = [this](const mx::FixMessage& message) {
            std::lock_guard lock(mutex);
            outbound.push_back(message);
            return DaemonOrderEntrySendOutcome{
                sorx::adapters::LocalDispatchState::AcceptedLocally,
                "captured",
            };
        };
        s.order_entry_transport = std::move(tx);
        return s;
    }

    [[nodiscard]] std::vector<mx::FixMessage> snapshot() const {
        std::lock_guard lock(mutex);
        return outbound;
    }
};

[[nodiscard]] sorx::adapters::MockXMdPublication make_live_book_pub(
    const VenueId venue,
    const InstrumentId instrument,
    const std::uint64_t seq,
    const Price ask_price,
    const Quantity ask_qty) {
    sorx::md::BookView book{};
    book.venue = venue;
    book.channel = sorx::ChannelId{100U + venue.value()};
    book.profile = sorx::ProfileId{201U};
    book.instrument = instrument;
    book.feed_state = MarketDataState::Live;
    book.trading_state = InstrumentState::Trading;
    book.feed_session_epoch = 1U;
    book.recovery_generation = 1U;
    book.view_generation = seq;
    book.last_applied_sequence = seq;
    book.next_sequence = seq + 1U;
    book.exchange_timestamp_ns = static_cast<std::int64_t>(seq * 1'000U);
    book.local_receive_time_ns = seq * 1'000U;
    book.local_publication_time_ns = seq * 1'000U + 10U;
    book.bid_count = 1U;
    book.bids[0] = sorx::md::Level{
        Price{ask_price.units > 10 ? ask_price.units - 5 : 1},
        Quantity{10U},
        1U,
    };
    book.ask_count = 1U;
    book.asks[0] = sorx::md::Level{ask_price, ask_qty, 1U};
    assert(book.valid());

    sorx::md::EngineUpdate update;
    update.state = MarketDataState::Live;
    update.publications.push_back(book);
    return sorx::adapters::MockXMdPublication{seq, std::move(update)};
}

void make_venue_ready(
    SorDaemon& daemon,
    const VenueId venue,
    const Price ask_price,
    const Quantity ask_qty,
    const std::uint64_t seq = 1U) {
    auto* vs = daemon.venue_session(venue);
    assert(vs != nullptr);
    assert(vs->ingest_test_order_entry_state(OrderEntryState::Ready));
    assert(vs->try_publish_test_market_data(
        make_live_book_pub(venue, InstrumentId{1U}, seq, ask_price, ask_qty)));
}

void test_exclusive_lock_contention() {
    TempDir dir{"lock"};
    const auto cfg = parse_cfg(make_daemon_yaml(dir.path(), true));
    CapturedVenue va;
    CapturedVenue vb;

    DaemonOptions opts1;
    opts1.validated = cfg;
    opts1.venue_test_seams.emplace(VenueId{1U}, va.seams());
    opts1.venue_test_seams.emplace(VenueId{2U}, vb.seams());
    SorDaemon d1(std::move(opts1));
    d1.start();

    bool locked_out = false;
    try {
        CapturedVenue va2;
        CapturedVenue vb2;
        DaemonOptions opts2;
        opts2.validated = cfg;
        opts2.venue_test_seams.emplace(VenueId{1U}, va2.seams());
        opts2.venue_test_seams.emplace(VenueId{2U}, vb2.seams());
        SorDaemon d2(std::move(opts2));
        d2.start();
    } catch (const DaemonStartupError& ex) {
        locked_out = (ex.exit_code() == 75);
    }
    assert(locked_out);
    d1.stop();
}

void test_sobp_ingress_vs_management_plane_and_admin_controls() {
    TempDir dir{"planes"};
    const auto cfg = parse_cfg(make_daemon_yaml(dir.path(), false, true));

    // Use RingFramCommitLog here so multi-order SOBP + management assertions
    // execute at ~50 us/order without virtualized Windows disk-flush overhead.
    constexpr sorx::recorder::CommitLogConfiguration fram_cfg{
        2048U, 128U, 64U, false};
    std::vector<std::byte> fram_bytes(
        fram_cfg.capacity * sorx::recorder::kRingFramSlotBytes);
    auto fram = std::make_unique<sorx::recorder::RingFramCommitLog>(
        fram_bytes,
        fram_cfg.cancel_reserved_capacity,
        fram_cfg.reconciliation_reserved_capacity);

    CapturedVenue va;
    CapturedVenue vb;
    DaemonOptions opts;
    opts.validated = cfg;
    opts.ready_file_path = dir.path() / "ready.json";
    opts.custom_commit_log = std::move(fram);
    opts.venue_test_seams.emplace(VenueId{1U}, va.seams());
    opts.venue_test_seams.emplace(VenueId{2U}, vb.seams());

    SorDaemon daemon(std::move(opts));
    daemon.start();
    assert(fs::exists(dir.path() / "ready.json"));

    ManagementClient mgmt(daemon.bound_management_endpoint());
    const auto initial_status = mgmt.get_status();
    assert(initial_status.appliance_status ==
           wire::ApplianceStatus::RecoveryOnly);
    assert(initial_status.recovery_pending);
    assert(!initial_status.routing_enabled);

    // Connect northbound SOBP client while still RecoveryOnly: order must reject
    // with RoutingUnavailable.
    SobpClient client(daemon.bound_ingress_endpoint(), 77U);
    client.connect_and_logon("ACCOUNT-DAEMON");
    assert(client.last_status() == wire::ApplianceStatus::RecoveryOnly);

    wire::NewOrderPayload early_order{};
    early_order.parent_order_id = 100U;
    early_order.instrument_id = 1U;
    early_order.side = wire::Side::Buy;
    early_order.intent = wire::RoutingIntent::AggressiveIoc;
    early_order.quantity = 2U;
    early_order.limit_price = 100;
    assert(wire::assign_text(early_order.client_order_id, "EARLY-1"));
    const auto early_resp = client.send_new_order(1U, early_order);
    assert(early_resp.header.message_type == wire::MessageType::Reject);
    assert(std::get<wire::RejectPayload>(early_resp.payload).code ==
           wire::RejectCode::RoutingUnavailable);

    // Bring both venues Ready with distinct liquidity: Venue B has 4 @ 99,
    // Venue A has 2 @ 100.
    make_venue_ready(daemon, VenueId{1U}, Price{100}, Quantity{2U}, 1U);
    make_venue_ready(daemon, VenueId{2U}, Price{99}, Quantity{4U}, 1U);
    assert(daemon.venue_session(VenueId{1U})->try_publish_test_market_data(
        make_live_book_pub(
            VenueId{1U}, InstrumentId{2U}, 2U, Price{100}, Quantity{5U})));

    wait_until([&] {
        return mgmt.get_status().appliance_status ==
               wire::ApplianceStatus::Ready;
    });

    // Verify #18 inspection surface: RIB, FIB, explicit algorithms, adapter
    // readiness, and coordinator-pinned book slots.
    const auto inspected = mgmt.inspect_router();
    assert(inspected.status.routing_enabled);
    assert(inspected.router.rib_routes.size() == 3U);
    assert(inspected.router.fib_entries.size() == 2U);
    assert(inspected.router.instruments.size() == 2U);
    assert(inspected.router.instruments[0].algorithm ==
           RoutingAlgorithm::PricePriority);
    assert(inspected.router.instruments[1].algorithm ==
           RoutingAlgorithm::Unassigned);
    assert(inspected.venue_adapters.size() == 2U);
    assert(inspected.venue_adapters[0].feed_ready &&
           inspected.venue_adapters[0].order_entry_ready);
    assert(inspected.venue_adapters[1].feed_ready &&
           inspected.venue_adapters[1].order_entry_ready);
    assert(!inspected.router.adjacency_slots.empty());

    // 1. Unassigned instrument order is fail-closed rejected with
    //    RoutingUnavailable and creates zero children.
    wire::NewOrderPayload unassigned_ord{};
    unassigned_ord.parent_order_id = 101U;
    unassigned_ord.instrument_id = 2U;
    unassigned_ord.side = wire::Side::Buy;
    unassigned_ord.intent = wire::RoutingIntent::AggressiveIoc;
    unassigned_ord.quantity = 2U;
    unassigned_ord.limit_price = 100;
    assert(wire::assign_text(unassigned_ord.client_order_id, "UNASSIGNED-1"));
    const auto un_ack = client.send_new_order(2U, unassigned_ord);
    assert(un_ack.header.message_type == wire::MessageType::Reject);
    assert(std::get<wire::RejectPayload>(un_ack.payload).code ==
           wire::RejectCode::RoutingUnavailable);
    assert(va.snapshot().empty() && vb.snapshot().empty());

    // 2. Two-venue split order: request 7 @ 100 -> 4 @ Venue B (99), 2 @ Venue A
    //    (100), 1 unrouted remainder.
    wire::NewOrderPayload split_ord{};
    split_ord.parent_order_id = 102U;
    split_ord.instrument_id = 1U;
    split_ord.side = wire::Side::Buy;
    split_ord.intent = wire::RoutingIntent::AggressiveIoc;
    split_ord.quantity = 7U;
    split_ord.limit_price = 100;
    assert(wire::assign_text(split_ord.client_order_id, "SPLIT-7"));
    const auto split_ack = client.send_new_order(3U, split_ord);
    assert(split_ack.header.message_type == wire::MessageType::DurableAck);

    wait_until([&] {
        return va.snapshot().size() == 1U && vb.snapshot().size() == 1U;
    });
    const auto a_new = va.snapshot().front();
    const auto b_new = vb.snapshot().front();
    assert(a_new.message_type == "D" && fix_tag(a_new, 38) == "2");
    assert(b_new.message_type == "D" && fix_tag(b_new, 38) == "4");

    assert(daemon.venue_session(VenueId{2U})->ingest_test_fix_application(
        "8",
        1U,
        std::array<mx::FixField, 8U>{{
            {11, fix_tag(b_new, 11)},
            {17, "EX-B-1"},
            {150, "F"},
            {39, "2"},
            {14, "4"},
            {151, "0"},
            {32, "4"},
            {31, "0.99"},
        }}));
    assert(daemon.venue_session(VenueId{1U})->ingest_test_fix_application(
        "8",
        1U,
        std::array<mx::FixField, 8U>{{
            {11, fix_tag(a_new, 11)},
            {17, "EX-A-1"},
            {150, "F"},
            {39, "2"},
            {14, "2"},
            {151, "0"},
            {32, "2"},
            {31, "1.00"},
        }}));

    bool saw_terminal_exec = false;
    const auto exec_deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < exec_deadline &&
           !saw_terminal_exec) {
        if (const auto msg = client.poll_message(50ms)) {
            if (msg->header.message_type == wire::MessageType::Execution) {
                const auto& ep = std::get<wire::ExecutionPayload>(msg->payload);
                if (ep.parent_order_id == 102U && ep.cumulative_quantity == 6U &&
                    ep.leaves_quantity == 0U) {
                    saw_terminal_exec = true;
                }
            }
        }
    }
    assert(saw_terminal_exec);

    // 3. Rest passive GTC order at Venue B (passive_priority = 1), withdraw
    //    Venue B via Management IPC, verify new orders exclude B while resting
    //    child retains ownership and cancels cleanly on Venue B!
    wire::NewOrderPayload passive_ord{};
    passive_ord.parent_order_id = 103U;
    passive_ord.instrument_id = 1U;
    passive_ord.side = wire::Side::Buy;
    passive_ord.intent = wire::RoutingIntent::PassiveGtc;
    passive_ord.quantity = 3U;
    passive_ord.limit_price = 90;
    assert(wire::assign_text(passive_ord.client_order_id, "PASSIVE-B"));
    assert(client.send_new_order(4U, passive_ord).header.message_type ==
           wire::MessageType::DurableAck);
    wait_until([&] { return vb.snapshot().size() == 2U; });
    const std::string passive_clordid = fix_tag(vb.snapshot().back(), 11);
    assert(daemon.venue_session(VenueId{2U})->ingest_test_fix_application(
        "8",
        2U,
        std::array<mx::FixField, 6U>{{
            {11, passive_clordid},
            {17, "EX-B-NEW"},
            {150, "0"},
            {39, "0"},
            {14, "0"},
            {151, "3"},
        }}));

    const auto gen_before = mgmt.get_status().candidate_table_generation;
    const auto withdraw = mgmt.set_venue_admin(VenueId{2U}, AdminState::Down);
    assert(withdraw.receipt.accepted());
    assert(withdraw.candidate_table_generation > gen_before);

    wire::CancelOrderPayload cancel_passive{};
    cancel_passive.parent_order_id = 103U;
    assert(wire::assign_text(cancel_passive.client_order_id, "CXL-PASSIVE-B"));
    assert(client.send_cancel_order(5U, cancel_passive).header.message_type ==
           wire::MessageType::DurableAck);
    wait_until([&] {
        const auto msgs = vb.snapshot();
        return msgs.size() == 3U && msgs.back().message_type == "F";
    });

    // 4. Kill switch toggle via Management IPC.
    const auto ks_on = mgmt.set_kill_switch(true, "operator drill");
    assert(ks_on.receipt.accepted() && ks_on.kill_switch_active);
    wire::NewOrderPayload blocked_ord = early_order;
    blocked_ord.parent_order_id = 104U;
    assert(wire::assign_text(blocked_ord.client_order_id, "KS-BLOCKED"));
    const auto ks_rej = client.send_new_order(6U, blocked_ord);
    assert(ks_rej.header.message_type == wire::MessageType::Reject);
    assert(std::get<wire::RejectPayload>(ks_rej.payload).code ==
           wire::RejectCode::RoutingUnavailable);
    const auto ks_off = mgmt.set_kill_switch(false, "clear");
    assert(ks_off.receipt.accepted() && !ks_off.kill_switch_active);

    client.close();
    daemon.stop();
    assert(!fs::exists(dir.path() / "ready.json"));
}

void test_recovery_reconciliation_reconnect_ambiguity_and_cancel_drain(
    const bool use_file_commit_log) {
    TempDir dir{use_file_commit_log ? "recovery-wal" : "recovery-journal"};
    const auto cfg = parse_cfg(make_daemon_yaml(dir.path(), use_file_commit_log));

    std::string ambiguous_clordid;
    {
        // Phase 1: create one Prepared unsent child (Venue B egress held) and
        // one DispatchStarted uncertain child (Venue A dispatched without venue
        // report before process crash/stop).
        CapturedVenue va;
        CapturedVenue vb;
        vb.allow_egress.store(false, std::memory_order_release);

        DaemonOptions opts;
        opts.validated = cfg;
        opts.venue_test_seams.emplace(VenueId{1U}, va.seams());
        opts.venue_test_seams.emplace(VenueId{2U}, vb.seams());
        SorDaemon d1(std::move(opts));
        d1.start();
        make_venue_ready(d1, VenueId{1U}, Price{100}, Quantity{5U}, 1U);
        make_venue_ready(d1, VenueId{2U}, Price{99}, Quantity{5U}, 1U);
        wait_until([&] {
            return d1.appliance_status() == wire::ApplianceStatus::Ready;
        });

        // Parent 10 -> passive GTC routed to Venue B (passive_priority = 1),
        // stays Prepared because vb.allow_egress == false!
        assert(d1.runtime()
                   .submit(ParentOrder{
                       ParentOrderId{10U},
                       InstrumentId{1U},
                       Side::Buy,
                       Quantity{2U},
                       Price{90},
                       RoutingIntent::PassiveGTC})
                   .accepted());

        // Parent 11 -> aggressive IOC 2 lots @ 100 after withdrawing Venue B ->
        // routes to Venue A, transmits 35=D (DispatchStarted + AcceptedLocally),
        // no ExecutionReport arrives before stop!
        assert(d1.runtime().set_venue_admin(VenueId{2U}, AdminState::Down).accepted());
        assert(d1.runtime()
                   .submit(ParentOrder{
                       ParentOrderId{11U},
                       InstrumentId{1U},
                       Side::Buy,
                       Quantity{2U},
                       Price{100},
                       RoutingIntent::AggressiveIOC})
                   .accepted());
        wait_until([&] { return va.snapshot().size() == 1U; });
        ambiguous_clordid = fix_tag(va.snapshot().front(), 11);
        d1.stop();
        assert(fs::exists(dir.path() / "state" / "orders.checkpoint"));
    }

    {
        // Phase 2: restart SorDaemon from durable disk state.
        // - Venue B withdrawal (AdminState::Down) must be preserved.
        // - Parent 10's Prepared child must reconcile as DefinitelyUnsent (risk 0).
        // - Parent 11's child had no terminal venue outcome -> Ambiguous (risk 2).
        // - Reconnecting FIX (Disconnected -> Ready) + LIVE MD alone MUST NOT
        //   exit RecoveryOnly!
        CapturedVenue va;
        CapturedVenue vb;
        DaemonOptions opts;
        opts.validated = cfg;
        opts.venue_test_seams.emplace(VenueId{1U}, va.seams());
        opts.venue_test_seams.emplace(VenueId{2U}, vb.seams());
        SorDaemon d2(std::move(opts));
        d2.start();

        ManagementClient mgmt(d2.bound_management_endpoint());
        const auto after_boot = mgmt.inspect_router();
        assert(after_boot.status.appliance_status ==
               wire::ApplianceStatus::RecoveryOnly);
        assert(after_boot.status.recovery_pending);
        assert(after_boot.status.ambiguous_children == 1U);
        // Preserved Venue B withdrawal across restart:
        assert(after_boot.router.venues[1].active_rib_admin_state ==
               AdminState::Down);

        for (const auto& child : after_boot.router.children) {
            if (child.parent == ParentOrderId{10U}) {
                // DefinitelyUnsent keeps Prepared ownership & re-queues for
                // retry without ambiguity.
                assert(child.state == ChildState::Prepared);
                assert(child.risk_reservation == Quantity{2U});
            } else if (child.parent == ParentOrderId{11U}) {
                assert(child.state == ChildState::Ambiguous);
                assert(child.risk_reservation == Quantity{2U});
            }
        }

        // Canceling the unsent Prepared parent during recovery cancels locally
        // and releases its risk immediately with zero venue wire messages.
        assert(d2.runtime().cancel(ParentOrderId{10U}).accepted());
        assert(vb.snapshot().empty());

        // Simulate FIX logon, disconnect, and reconnect + fresh LIVE books.
        make_venue_ready(d2, VenueId{1U}, Price{100}, Quantity{5U}, 10U);
        assert(d2.venue_session(VenueId{1U})->ingest_test_order_entry_state(
            OrderEntryState::Disconnected));
        assert(d2.venue_session(VenueId{1U})->ingest_test_order_entry_state(
            OrderEntryState::Ready));
        make_venue_ready(d2, VenueId{2U}, Price{99}, Quantity{5U}, 10U);
        std::this_thread::sleep_for(25ms);

        // Reconnect alone MUST NOT resolve the ambiguous child or open routing!
        const auto still_recovering = mgmt.get_status();
        assert(still_recovering.appliance_status ==
               wire::ApplianceStatus::RecoveryOnly);
        assert(still_recovering.recovery_pending);
        assert(!still_recovering.routing_enabled);
        assert(still_recovering.ambiguous_children == 1U);

        // Deliver definitive venue ExecutionReport (Filled) for ambiguous child:
        assert(d2.venue_session(VenueId{1U})->ingest_test_fix_application(
            "8",
            5U,
            std::array<mx::FixField, 8U>{{
                {11, ambiguous_clordid},
                {17, "RECOVERED-FILL-11"},
                {150, "F"},
                {39, "2"},
                {14, "2"},
                {151, "0"},
                {32, "2"},
                {31, "1.00"},
            }}));

        wait_until([&] {
            const auto st = mgmt.get_status();
            return st.appliance_status == wire::ApplianceStatus::Ready &&
                   !st.recovery_pending && st.routing_enabled &&
                   st.ambiguous_children == 0U;
        });

        // Now verify orderly shutdown drains a pending cancel!
        assert(mgmt.set_venue_admin(VenueId{2U}, AdminState::Up)
                   .receipt.accepted());
        SobpClient client(d2.bound_ingress_endpoint(), 88U);
        client.connect_and_logon("ACCOUNT-DAEMON");
        wire::NewOrderPayload rest_ord{};
        rest_ord.parent_order_id = 20U;
        rest_ord.instrument_id = 1U;
        rest_ord.side = wire::Side::Buy;
        rest_ord.intent = wire::RoutingIntent::PassiveGtc;
        rest_ord.quantity = 3U;
        rest_ord.limit_price = 90;
        assert(wire::assign_text(rest_ord.client_order_id, "DRAIN-NEW-20"));
        assert(client.send_new_order(1U, rest_ord).header.message_type ==
               wire::MessageType::DurableAck);
        wait_until([&] { return vb.snapshot().size() == 1U; });
        const std::string rest_clordid = fix_tag(vb.snapshot().front(), 11);
        assert(d2.venue_session(VenueId{2U})->ingest_test_fix_application(
            "8",
            6U,
            std::array<mx::FixField, 6U>{{
                {11, rest_clordid},
                {17, "EX-REST-20"},
                {150, "0"},
                {39, "0"},
                {14, "0"},
                {151, "3"},
            }}));

        // Hold Venue B egress while submitting CancelOrder, then release during
        // orderly stop() so shutdown cancel-drain transmits 35=F!
        vb.allow_egress.store(false, std::memory_order_release);
        wire::CancelOrderPayload cxl{};
        cxl.parent_order_id = 20U;
        assert(wire::assign_text(cxl.client_order_id, "DRAIN-CXL-20"));
        assert(client.send_cancel_order(2U, cxl).header.message_type ==
               wire::MessageType::DurableAck);
        assert(d2.runtime().pending_cancel_egress_count(VenueId{2U}) == 1U);
        client.close();

        std::thread unblocker([&vb] {
            std::this_thread::sleep_for(5ms);
            vb.allow_egress.store(true, std::memory_order_release);
        });
        d2.stop();
        unblocker.join();

        const auto sent_b = vb.snapshot();
        assert(sent_b.size() == 2U && sent_b.back().message_type == "F");
    }
}

struct ChildProcess final {
#ifdef _WIN32
    PROCESS_INFORMATION pi{};
    bool active{};
#else
    pid_t pid{-1};
    bool active{};
#endif

    void launch(const std::vector<std::string>& args) {
#ifdef _WIN32
        std::string cmd;
        for (std::size_t i = 0U; i < args.size(); ++i) {
            if (i > 0U) {
                cmd.push_back(' ');
            }
            cmd.push_back('"');
            cmd += args[i];
            cmd.push_back('"');
        }
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        std::vector<char> mutable_cmd(cmd.begin(), cmd.end());
        mutable_cmd.push_back('\0');
        const BOOL ok = ::CreateProcessA(
            nullptr,
            mutable_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NEW_PROCESS_GROUP,
            nullptr,
            nullptr,
            &si,
            &pi);
        assert(ok != 0);
        active = true;
#else
        pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            std::vector<char*> argv;
            argv.reserve(args.size() + 1U);
            for (const auto& a : args) {
                argv.push_back(const_cast<char*>(a.c_str()));
            }
            argv.push_back(nullptr);
            ::execv(args[0].c_str(), argv.data());
            std::_Exit(127);
        }
        active = true;
#endif
    }

    [[nodiscard]] int wait_exit() {
        assert(active);
        active = false;
#ifdef _WIN32
        const DWORD waited = ::WaitForSingleObject(pi.hProcess, 15'000);
        assert(waited == WAIT_OBJECT_0);
        DWORD code = 999U;
        assert(::GetExitCodeProcess(pi.hProcess, &code) != 0);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return static_cast<int>(code);
#else
        int status = 0;
        const pid_t rc = ::waitpid(pid, &status, 0);
        assert(rc == pid);
        assert(WIFEXITED(status));
        return WEXITSTATUS(status);
#endif
    }

    ~ChildProcess() {
        if (active) {
#ifdef _WIN32
            (void)::TerminateProcess(pi.hProcess, 99U);
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
#endif
        }
    }
};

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
    return end == std::string::npos ? std::string{}
                                    : json.substr(start, end - start);
}

void test_sorxd_subprocess_lifecycle_and_host_tuning_portability() {
    TempDir dir{"subprocess"};
    const fs::path yaml_path = dir.path() / "sorxd.yaml";
    const fs::path ready_path = dir.path() / "ready.json";
    {
        std::ofstream out(yaml_path, std::ios::binary | std::ios::trunc);
        assert(out);
        out << make_daemon_yaml(dir.path(), false, false, false);
    }

    ChildProcess proc;
    proc.launch({
        SORX_DAEMON_EXECUTABLE,
        "--config",
        yaml_path.string(),
        "--ready-file",
        ready_path.string(),
    });

    std::string mgmt_ep;
    std::string ingress_ep;
    wait_until([&] {
        if (!fs::exists(ready_path)) {
            return false;
        }
        std::ifstream in(ready_path, std::ios::binary);
        const std::string content{
            std::istreambuf_iterator<char>{in},
            std::istreambuf_iterator<char>{}};
        mgmt_ep = extract_json_field(content, "management_endpoint");
        ingress_ep = extract_json_field(content, "ingress_endpoint");
        return !mgmt_ep.empty() && !ingress_ep.empty();
    });

    ManagementClient mgmt(mgmt_ep);
    const auto st = mgmt.get_status();
    assert(st.appliance_status == wire::ApplianceStatus::RecoveryOnly);
    assert(st.account_id == "ACCOUNT-DAEMON");
    // CPU 1023 + SO_BUSY_POLL 50 us must either apply or degrade non-fatally!
    assert(st.host_tuning.coordinator_affinity.applied() ||
           st.host_tuning.coordinator_affinity.degraded());
    assert(st.host_tuning.io_affinity.applied() ||
           st.host_tuning.io_affinity.degraded());
    assert(st.host_tuning.socket_busy_poll.applied() ||
           st.host_tuning.socket_busy_poll.degraded());

    // Second sorxd process against the same state directory must fail closed (75).
    ChildProcess duplicate_proc;
    duplicate_proc.launch({
        SORX_DAEMON_EXECUTABLE,
        "--config",
        yaml_path.string(),
    });
    assert(duplicate_proc.wait_exit() == 75);

#if !defined(SORX_HAS_QUICKFIX_ENABLED)
    // In dependency-free builds (SORX_ENABLE_QUICKFIX=OFF), requesting a live
    // FIX order_entry_endpoint fails closed honestly with exit code 78.
    TempDir live_oe_dir{"no-qf-fail-closed"};
    const fs::path live_oe_yaml = live_oe_dir.path() / "live-oe.yaml";
    {
        std::ofstream out(live_oe_yaml, std::ios::binary | std::ios::trunc);
        assert(out);
        out << make_daemon_yaml(live_oe_dir.path(), false, false, true);
    }
    ChildProcess no_qf_proc;
    no_qf_proc.launch({
        SORX_DAEMON_EXECUTABLE,
        "--config",
        live_oe_yaml.string(),
    });
    assert(no_qf_proc.wait_exit() == 78);
#endif

    mgmt.request_shutdown();
    assert(proc.wait_exit() == 0);
}

}  // namespace

int main() {
    test_exclusive_lock_contention();
    test_sobp_ingress_vs_management_plane_and_admin_controls();
    test_recovery_reconciliation_reconnect_ambiguity_and_cancel_drain(false);
    test_recovery_reconciliation_reconnect_ambiguity_and_cancel_drain(true);
    test_sorxd_subprocess_lifecycle_and_host_tuning_portability();
    return 0;
}
