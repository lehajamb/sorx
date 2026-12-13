#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "sorx/runtime.hpp"
#include "sorx/persistence/journal.hpp"
#include "sorx/recorder/flight_recorder.hpp"
#include "sorx/support/endian_io.hpp"
#include "sorx/transcript.hpp"
#include "../src/embedded_forwarder.hpp"
#include "../src/persistence/transition_journal.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace sorx;

class RuntimeTestWireIdentityFactory final
    : public adapters::WireIdentityFactory {
public:
    explicit RuntimeTestWireIdentityFactory(const bool two_venues = false) {
        profiles_.push_back(adapters::WireProfileIdentity{
            VenueId{1U},
            ProfileId{2U},
            "MockXFIX44",
            "OE-SESSION-1",
            "FIX44.xml",
            "SORX",
            "MOCKX",
        });
        if (two_venues) {
            profiles_.push_back(adapters::WireProfileIdentity{
                VenueId{2U},
                ProfileId{2U},
                "MockXFIX44",
                "OE-SESSION-2",
                "FIX44.xml",
                "SORX",
                "MOCKX2",
            });
        }
    }

    std::span<const adapters::WireProfileIdentity> profiles()
        const noexcept override {
        return profiles_;
    }

    adapters::WireIdentityResult make(
        const adapters::WireIdentityRequest& request) const override {
        adapters::WireIdentityResult result;
        result.profile = request.profile;
        const bool known_profile = std::find(
            profiles_.begin(), profiles_.end(), request.profile) != profiles_.end();
        if (!known_profile ||
            !request.child || !request.parent ||
            request.parent_revision == 0U ||
            request.session_epoch == 0U ||
            (request.kind == adapters::DispatchAttemptKind::Cancel &&
             request.cancel_attempt_ordinal == 0U)) {
            return result;
        }
        result.wire_order_id =
            (request.kind == adapters::DispatchAttemptKind::New ?
                 "TEST-N" :
                 "TEST-C") +
            std::to_string(request.session_epoch) + "-" +
            std::to_string(request.parent_revision) + "-" +
            std::to_string(request.child.value());
        if (request.kind == adapters::DispatchAttemptKind::Cancel &&
            request.cancel_attempt_ordinal > 1U) {
            result.wire_order_id +=
                "-" + std::to_string(request.cancel_attempt_ordinal);
        }
        result.ok = true;
        return result;
    }

private:
    std::vector<adapters::WireProfileIdentity> profiles_;
};

std::shared_ptr<const adapters::WireIdentityFactory>
runtime_test_wire_factory(const bool two_venues = false) {
    return std::make_shared<RuntimeTestWireIdentityFactory>(two_venues);
}

std::filesystem::path temporary_journal() {
    const auto base = std::filesystem::temp_directory_path();
    const auto path = base / "sorx-runtime-test.journal";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.string() + ".lock", ignored);
    std::filesystem::remove(
        path.string() + ".checkpoint", ignored);
    std::filesystem::remove(path.string() + ".checkpoint", ignored);
    std::filesystem::remove(
        path.string() + ".checkpoint.tmp", ignored);
    return path;
}

RuntimeConfiguration configuration(const std::filesystem::path& journal_path) {
    config::ValidatedConfiguration validated;
    validated.schema_version = 1U;
    validated.account_id = "runtime-test";
    validated.ingress_capacity = 16U;
    validated.core.maximum_aggressive_venues = 1U;
    validated.core.risk.generation = 1U;

    const InstrumentRiskLimit instrument_limit{
        InstrumentId{7U},
        true,
        Quantity{100U},
        Quantity{100U},
        Notional{100'000U},
        Notional{100'000U},
        Price{1U},
        Price{1'000U},
        10U,
        10U,
        Quantity{1'000U},
    };
    const VenueRiskLimit venue_limit{
        VenueId{1U}, true, Quantity{1'000U}};
    validated.core.algorithms.push_back({instrument_limit.instrument, RoutingAlgorithm::PricePriority});
    validated.core.risk.instruments.push_back(instrument_limit);
    validated.core.risk.venues.push_back(venue_limit);
    validated.instruments.push_back(config::InstrumentConfiguration{
        InstrumentId{7U}, "ALPHA", instrument_limit});
    validated.venues.push_back(config::VenueConfiguration{
        VenueId{1U},
        "VENUE_1",
        AdminState::Up,
        venue_limit,
        8U,
        8U,
        1U,
        1U,
        ChannelId{1U},
        ProfileId{1U},
        ProfileId{2U},
        "MockXITCH",
        "MD-SESSION-1",
        "MockXFIX44",
        "OE-SESSION-1",
        "FIX44.xml",
        "SORX",
        "MOCKX",
        std::nullopt,
        std::nullopt,
        std::nullopt,
    });
    validated.routes.push_back(RouteConfig{
        VenueId{1U},
        InstrumentId{7U},
        "VENUE_1",
        "ALPHA",
        "ALPHA_1",
        *RationalConversion::create(1U, 1U),
        *RationalConversion::create(1U, 1U),
        VenueCapabilities{true, true},
        Quantity{100U},
        1U,
        1U,
        10U,
        AdminState::Up,
    });
    validated.route_critical_hash =
        config::compute_route_critical_hash(validated);
    validated.route_critical_hash_hex =
        config::sha256_hex(validated.route_critical_hash);

    RuntimeConfiguration result;
    result.validated = std::move(validated);
    result.journal_path = journal_path;
    result.checkpoint_interval_batches = 1U;
    return result;
}

CandidateRuntimeView live_view() {
    static std::uint64_t fixture_generation = 0U;
    const std::uint64_t generation = ++fixture_generation;
    md::BookView book;
    book.venue = VenueId{1U};
    book.channel = ChannelId{1U};
    book.profile = ProfileId{1U};
    book.instrument = InstrumentId{7U};
    book.feed_session_epoch = 1U;
    book.recovery_generation = generation;
    book.view_generation = generation;
    book.last_applied_sequence = generation * 10U;
    book.next_sequence = book.last_applied_sequence + 1U;
    book.local_receive_time_ns = 10U;
    book.local_publication_time_ns = 11U;
    book.feed_state = MarketDataState::Live;
    book.trading_state = InstrumentState::Trading;
    assert(book.push_bid(md::Level{Price{99U}, Quantity{10U}, 1U}));
    assert(book.push_ask(md::Level{Price{100U}, Quantity{10U}, 1U}));
    assert(book.valid());
    return CandidateRuntimeView{
        VenueId{1U},
        generation * 10U,
        book,
        MarketDataState::Live,
        OrderEntryState::Ready,
        EgressState::Ready,
        InstrumentState::Trading,
        true,
        true,
        true,
    };
}

struct Sink final : IParentReportSink {
    std::vector<ParentReport> reports;

    void on_parent_report(const ParentReport& report) override {
        reports.push_back(report);
    }
};

void publish_live(SorRuntime& runtime) {
    assert(runtime.publish(OrderEntrySessionEvent{
        VenueId{1U}, 1U, OrderEntryState::Ready}));
    assert(runtime.publish(RuntimeViewPublishedEvent{
        InstrumentId{7U}, live_view()}));
}

adapters::LocalDispatchResult accepted_new(
    const adapters::NewOrderIntent& intent) {
    adapters::LocalDispatchResult result;
    result.child = intent.child;
    result.state = adapters::LocalDispatchState::AcceptedLocally;
    result.kind = adapters::DispatchAttemptKind::New;
    result.attempt_id = intent.dispatch_attempt_id;
    result.venue = intent.venue;
    result.session_epoch = intent.session_epoch;
    result.wire_order_id = intent.wire_order_id;
    return result;
}

}  // namespace

int main() {
    {
        SorRuntime runtime(configuration(temporary_journal()), runtime_test_wire_factory());
        publish_live(runtime);
        assert(runtime.complete_recovery());
        ParentOrder request{ParentOrderId{1}, InstrumentId{7}, Side::Buy,
                            Quantity{1}, Price{100}, RoutingIntent::AggressiveIOC};
        assert(runtime.submit(request).accepted());
        assert(runtime.cancel(request.id).accepted());
        assert(!runtime.poll_egress(VenueId{1}));
        assert(!runtime.failed());
        request.id = ParentOrderId{2};
        assert(runtime.submit(request).accepted());
        const auto next = runtime.poll_egress(VenueId{1});
        assert(next && std::get<DispatchNewEffect>(*next).intent.parent == request.id);
    }
    {
        auto config = configuration(temporary_journal());
        config.validated.core.algorithms.clear();
        config.validated.route_critical_hash =
            config::compute_route_critical_hash(config.validated);
        config.validated.route_critical_hash_hex =
            config::sha256_hex(config.validated.route_critical_hash);
        SorRuntime runtime(std::move(config), runtime_test_wire_factory());
        publish_live(runtime);
        assert(runtime.complete_recovery());
        const auto receipt = runtime.submit({ParentOrderId{1U}, InstrumentId{7U}, Side::Buy,
                                             Quantity{1}, Price{100}, RoutingIntent::AggressiveIOC});
        assert(!receipt.accepted() && receipt.error == CommandError::AlgorithmUnassigned);
        assert(runtime.inspect().children.empty());
        assert(!runtime.poll_egress(VenueId{1U}));
    }
    const auto path = temporary_journal();
    {
        SorRuntime runtime(configuration(path), runtime_test_wire_factory());
        Sink sink;
        runtime.set_report_sink(sink);
        assert(runtime.recovery_pending());

        const ParentOrder order{
            ParentOrderId{1U},
            InstrumentId{7U},
            Side::Buy,
            Quantity{5U},
            Price{100U},
            RoutingIntent::AggressiveIOC,
        };
        const auto gated = runtime.submit(order);
        assert(!gated.accepted());
        assert(gated.error == CommandError::RecoveryInProgress);

        publish_live(runtime);
        assert(runtime.complete_recovery());

        const auto receipt = runtime.submit(order);
        assert(receipt.accepted());
        assert(receipt.ingress_sequence != 0U);
        assert(receipt.journal_record_id != 0U);
        runtime.clear_report_sink();
        assert(!sink.reports.empty());

        const auto effect = runtime.poll_egress(VenueId{1U});
        assert(effect.has_value());
        assert(std::holds_alternative<DispatchNewEffect>(*effect));
        const auto& dispatched_new =
            std::get<DispatchNewEffect>(*effect).intent;
        assert(dispatched_new.dispatch_attempt_id != 0U);

        auto state = runtime.inspect();
        const ChildSnapshot child = state.children.front();
        assert(runtime.publish(LocalDispatchEvent{
            accepted_new(dispatched_new)}));

        auto failed = live_view();
        failed.market_data_state = MarketDataState::Failed;
        failed.feed_sufficiently_fresh = false;
        failed.book->feed_state = MarketDataState::Failed;
        assert(runtime.publish(RuntimeViewPublishedEvent{
            InstrumentId{7U}, std::move(failed)}));

        const auto cancel = runtime.cancel(order.id);
        assert(cancel.accepted());
        const auto cancel_effect = runtime.poll_egress(VenueId{1U});
        assert(cancel_effect.has_value());
        assert(std::holds_alternative<DispatchCancelEffect>(*cancel_effect));
    }

    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.string() + ".lock", ignored);
    std::filesystem::remove(
        path.string() + ".checkpoint", ignored);

    const auto restart_path =
        std::filesystem::temp_directory_path() /
        "sorx-runtime-restart-test.journal";
    std::filesystem::remove(restart_path, ignored);
    std::filesystem::remove(
        restart_path.string() + ".lock", ignored);
    std::filesystem::remove(
        restart_path.string() + ".checkpoint", ignored);
    {
        SorRuntime seeded(
            configuration(restart_path), runtime_test_wire_factory());
        publish_live(seeded);
        assert(seeded.complete_recovery());
        const ParentOrder prepared_order{
            ParentOrderId{10U},
            InstrumentId{7U},
            Side::Buy,
            Quantity{5U},
            Price{100U},
            RoutingIntent::AggressiveIOC,
        };
        assert(seeded.submit(prepared_order).accepted());
        assert(seeded.inspect().children.front().state ==
               ChildState::Prepared);
    }

    ChildSnapshot prepared_child;
    {
        SorRuntime recovered(
            configuration(restart_path), runtime_test_wire_factory());
        assert(recovered.recovery_pending());
        auto state = recovered.inspect();
        assert(state.parents.size() == 1U);
        assert(state.children.size() == 1U);
        prepared_child = state.children.front();
        assert(prepared_child.state == ChildState::Prepared);
        assert(!recovered.complete_recovery());

        publish_live(recovered);
        assert(recovered.publish(ReconciliationEvent{
            prepared_child.id,
            ReconciliationDisposition::DefinitelyUnsent,
            Quantity{},
        }));
        const auto retry = recovered.poll_egress(VenueId{1U});
        assert(retry.has_value());
        const auto& retry_new = std::get<DispatchNewEffect>(*retry);
        assert(retry_new.intent.child == prepared_child.id);
        assert(retry_new.intent.wire_order_id ==
               prepared_child.wire_order_id);

        assert(retry_new.intent.dispatch_attempt_id != 0U);
        assert(recovered.publish(LocalDispatchEvent{
            accepted_new(retry_new.intent)}));
        adapters::NormalizedExecutionReport acknowledgement;
        acknowledgement.venue = prepared_child.venue;
        acknowledgement.session_epoch = prepared_child.session_epoch;
        acknowledgement.wire_order_id = prepared_child.wire_order_id;
        acknowledgement.execution_id = "RECOVERY-ACK";
        acknowledgement.durable_report_key = "RECOVERY-ACK";
        acknowledgement.kind = adapters::ExecutionKind::Acknowledged;
        acknowledgement.status =
            adapters::NormalizedOrderStatus::Working;
        acknowledgement.cumulative_quantity = Quantity{};
        acknowledgement.leaves_quantity = prepared_child.ordered;
        assert(recovered.publish(
            ExecutionReportEvent{acknowledgement}));
        assert(recovered.complete_recovery());

        const ParentOrder second{
            ParentOrderId{11U},
            InstrumentId{7U},
            Side::Buy,
            Quantity{3U},
            Price{100U},
            RoutingIntent::AggressiveIOC,
        };
        assert(recovered.submit(second).accepted());
        state = recovered.inspect();
        assert(state.children.size() == 2U);
        assert(state.children.back().id.value() >
               prepared_child.id.value());
        const auto uncertain =
            recovered.poll_egress(VenueId{1U});
        assert(uncertain.has_value());
        assert(std::get<DispatchNewEffect>(*uncertain)
                   .intent.child == state.children.back().id);
    }

    {
        SorRuntime recovered_after_dispatch(
            configuration(restart_path), runtime_test_wire_factory());
        assert(recovered_after_dispatch.recovery_pending());
        const auto state = recovered_after_dispatch.inspect();
        assert(state.children.size() == 2U);
        const auto& uncertain = state.children.back();
        assert(uncertain.state == ChildState::Ambiguous);
        assert(uncertain.risk_reservation == uncertain.ordered);
        assert(state.parents.back().state == ParentState::Suspended);
        assert(!recovered_after_dispatch.complete_recovery());
    }

    for (const bool use_fram : {false, true}) {
        // Public runtime red-to-green gate: 5-lot NEW -> venue ACK -> cancel ->
        // late local DefinitelyUnsent, plus CancelRejected ordinal across file & FRAM restart.
        const auto race_path = use_fram
            ? std::filesystem::path{}
            : (std::filesystem::temp_directory_path() / "sorx-runtime-ack-cancel-race.journal");
        if (!use_fram) {
            std::filesystem::remove(race_path, ignored);
            std::filesystem::remove(race_path.string() + ".lock", ignored);
            std::filesystem::remove(race_path.string() + ".checkpoint", ignored);
            std::filesystem::remove(race_path.string() + ".checkpoint.tmp", ignored);
        }
        std::vector<std::byte> fram_medium(2048U * recorder::kRingFramSlotBytes);
        const auto make_log = [&](const bool reopen) -> std::unique_ptr<recorder::ICommitLog> {
            if (!use_fram) return nullptr;
            return std::make_unique<recorder::RingFramCommitLog>(
                fram_medium, 128U, 64U, reopen);
        };

        std::string first_cancel_wire;
        std::string second_cancel_wire;
        ChildSnapshot active_child;
        {
            auto cfg = configuration(race_path);
            cfg.validated.venues.front().cancel_egress_capacity = 4U;
            cfg.validated.venues.front().normal_egress_capacity = 4U;
            cfg.validated.route_critical_hash =
                config::compute_route_critical_hash(cfg.validated);
            cfg.validated.route_critical_hash_hex =
                config::sha256_hex(cfg.validated.route_critical_hash);

            SorRuntime runtime(cfg, runtime_test_wire_factory(), make_log(false));
            publish_live(runtime);
            assert(runtime.complete_recovery());

            const ParentOrder gtc{
                ParentOrderId{501U},
                InstrumentId{7U},
                Side::Buy,
                Quantity{5U},
                Price{98U},
                RoutingIntent::PassiveGTC,
            };
            assert(runtime.submit(gtc).accepted());
            const auto polled_new = runtime.poll_egress(VenueId{1U});
            assert(polled_new.has_value());
            const auto& new_intent = std::get<DispatchNewEffect>(*polled_new).intent;

            adapters::NormalizedExecutionReport venue_ack;
            venue_ack.venue = new_intent.venue;
            venue_ack.session_epoch = new_intent.session_epoch;
            venue_ack.wire_order_id = new_intent.wire_order_id;
            venue_ack.execution_id = "VENUE-ACK-501";
            venue_ack.durable_report_key = "VENUE-ACK-501";
            venue_ack.kind = adapters::ExecutionKind::Acknowledged;
            venue_ack.status = adapters::NormalizedOrderStatus::Working;
            venue_ack.cumulative_quantity = Quantity{};
            venue_ack.leaves_quantity = Quantity{5U};
            assert(runtime.publish(ExecutionReportEvent{venue_ack}));

            assert(runtime.cancel(gtc.id).accepted());
            const auto replace_after_cancel = runtime.replace(
                ParentReplace{gtc.id, Quantity{6U}, Price{98U}});
            assert(!replace_after_cancel.accepted());
            assert(replace_after_cancel.error == CommandError::InvalidCommand);

            adapters::LocalDispatchResult late_unsent = accepted_new(new_intent);
            late_unsent.state = adapters::LocalDispatchState::DefinitelyUnsent;
            late_unsent.detail = "late local callback after venue ack";
            assert(runtime.publish(LocalDispatchEvent{late_unsent}));

            const auto polled_cancel_1 = runtime.poll_egress(VenueId{1U});
            assert(polled_cancel_1.has_value());
            assert(!runtime.poll_egress(VenueId{1U}).has_value());
            const auto& cancel_1 =
                std::get<DispatchCancelEffect>(*polled_cancel_1).intent;
            first_cancel_wire = cancel_1.cancel_wire_order_id;

            auto state = runtime.inspect();
            assert(state.children.size() == 1U);
            assert(state.children.front().risk_reservation == Quantity{5U});
            assert(state.parents.front().state == ParentState::CancelPending);

            adapters::LocalDispatchResult cancel_1_accepted;
            cancel_1_accepted.child = cancel_1.child;
            cancel_1_accepted.state = adapters::LocalDispatchState::AcceptedLocally;
            cancel_1_accepted.kind = adapters::DispatchAttemptKind::Cancel;
            cancel_1_accepted.attempt_id = cancel_1.dispatch_attempt_id;
            cancel_1_accepted.venue = cancel_1.venue;
            cancel_1_accepted.session_epoch = cancel_1.session_epoch;
            cancel_1_accepted.wire_order_id = cancel_1.cancel_wire_order_id;
            assert(runtime.publish(LocalDispatchEvent{cancel_1_accepted}));

            adapters::NormalizedExecutionReport cxl_rej_1;
            cxl_rej_1.venue = cancel_1.venue;
            cxl_rej_1.session_epoch = cancel_1.session_epoch;
            cxl_rej_1.wire_order_id = new_intent.wire_order_id;
            cxl_rej_1.cancel_wire_order_id = first_cancel_wire;
            cxl_rej_1.durable_report_key = "CXLREJ-501-1";
            cxl_rej_1.kind = adapters::ExecutionKind::CancelRejected;
            cxl_rej_1.status = adapters::NormalizedOrderStatus::Working;
            assert(runtime.publish(ExecutionReportEvent{cxl_rej_1}));

            assert(runtime.cancel(gtc.id).accepted());
            const auto polled_cancel_2 = runtime.poll_egress(VenueId{1U});
            assert(polled_cancel_2.has_value());
            const auto& cancel_2 =
                std::get<DispatchCancelEffect>(*polled_cancel_2).intent;
            second_cancel_wire = cancel_2.cancel_wire_order_id;
            assert(second_cancel_wire != first_cancel_wire);

            adapters::LocalDispatchResult cancel_2_accepted;
            cancel_2_accepted.child = cancel_2.child;
            cancel_2_accepted.state = adapters::LocalDispatchState::AcceptedLocally;
            cancel_2_accepted.kind = adapters::DispatchAttemptKind::Cancel;
            cancel_2_accepted.attempt_id = cancel_2.dispatch_attempt_id;
            cancel_2_accepted.venue = cancel_2.venue;
            cancel_2_accepted.session_epoch = cancel_2.session_epoch;
            cancel_2_accepted.wire_order_id = second_cancel_wire;
            assert(runtime.publish(LocalDispatchEvent{cancel_2_accepted}));
            active_child = runtime.inspect().children.front();
        }
        {
            auto cfg = configuration(race_path);
            cfg.validated.venues.front().cancel_egress_capacity = 4U;
            cfg.validated.venues.front().normal_egress_capacity = 4U;
            cfg.validated.route_critical_hash =
                config::compute_route_critical_hash(cfg.validated);
            cfg.validated.route_critical_hash_hex =
                config::sha256_hex(cfg.validated.route_critical_hash);

            SorRuntime restarted(cfg, runtime_test_wire_factory(), make_log(true));
            publish_live(restarted);

            // Delayed CancelRejected from attempt #1 after restart must leave attempt #2 intact.
            adapters::NormalizedExecutionReport stale_rej;
            stale_rej.venue = active_child.venue;
            stale_rej.session_epoch = active_child.session_epoch;
            stale_rej.wire_order_id = active_child.wire_order_id;
            stale_rej.cancel_wire_order_id = first_cancel_wire;
            stale_rej.durable_report_key = "CXLREJ-501-STALE";
            stale_rej.kind = adapters::ExecutionKind::CancelRejected;
            stale_rej.status = adapters::NormalizedOrderStatus::Working;
            assert(restarted.publish(ExecutionReportEvent{stale_rej}));

            auto state = restarted.inspect();
            assert(state.children.front().cancel_wire_order_id == second_cancel_wire);
            assert(state.children.front().risk_reservation == Quantity{5U});

            adapters::NormalizedExecutionReport terminal_canceled;
            terminal_canceled.venue = active_child.venue;
            terminal_canceled.session_epoch = active_child.session_epoch;
            terminal_canceled.wire_order_id = active_child.wire_order_id;
            terminal_canceled.execution_id = "CXL-TERM-501";
            terminal_canceled.durable_report_key = "CXL-TERM-501";
            terminal_canceled.kind = adapters::ExecutionKind::Canceled;
            terminal_canceled.status = adapters::NormalizedOrderStatus::Canceled;
            terminal_canceled.cumulative_quantity = Quantity{};
            terminal_canceled.leaves_quantity = Quantity{};
            assert(restarted.publish(ExecutionReportEvent{terminal_canceled}));

            state = restarted.inspect();
            assert(state.children.front().state == ChildState::Canceled);
            assert(state.children.front().risk_reservation == Quantity{});
            assert(state.parents.front().state == ParentState::Canceled);
        }

        if (!use_fram) {
            std::filesystem::remove(race_path, ignored);
            std::filesystem::remove(race_path.string() + ".lock", ignored);
            std::filesystem::remove(race_path.string() + ".checkpoint", ignored);
            std::filesystem::remove(race_path.string() + ".checkpoint.tmp", ignored);
        }
    }

    {
        // Committed terminal ExecutionReport during recovery clears the child's
        // recovery obligation without requiring a separate ReconciliationEvent.
        const auto obligation_path =
            std::filesystem::temp_directory_path() / "sorx-runtime-terminal-obligation.journal";
        std::filesystem::remove(obligation_path, ignored);
        std::filesystem::remove(obligation_path.string() + ".lock", ignored);
        std::filesystem::remove(obligation_path.string() + ".checkpoint", ignored);

        ChildSnapshot seeded_child;
        {
            SorRuntime runtime(configuration(obligation_path), runtime_test_wire_factory());
            publish_live(runtime);
            assert(runtime.complete_recovery());
            const ParentOrder gtc{
                ParentOrderId{610U}, InstrumentId{7U}, Side::Buy,
                Quantity{4U}, Price{98U}, RoutingIntent::PassiveGTC};
            assert(runtime.submit(gtc).accepted());
            const auto polled = runtime.poll_egress(VenueId{1U});
            assert(polled.has_value());
            const auto& sent = std::get<DispatchNewEffect>(*polled).intent;
            assert(runtime.publish(LocalDispatchEvent{accepted_new(sent)}));
            seeded_child = runtime.inspect().children.front();
        }
        {
            SorRuntime restarted(configuration(obligation_path), runtime_test_wire_factory());
            assert(restarted.recovery_pending());
            publish_live(restarted);
            assert(!restarted.complete_recovery());

            adapters::NormalizedExecutionReport terminal_fill;
            terminal_fill.venue = seeded_child.venue;
            terminal_fill.session_epoch = seeded_child.session_epoch;
            terminal_fill.wire_order_id = seeded_child.wire_order_id;
            terminal_fill.execution_id = "RECOVERY-DIRECT-FILL-610";
            terminal_fill.durable_report_key = "RECOVERY-DIRECT-FILL-610";
            terminal_fill.kind = adapters::ExecutionKind::Trade;
            terminal_fill.status = adapters::NormalizedOrderStatus::Filled;
            terminal_fill.last_quantity = Quantity{4U};
            terminal_fill.last_price = Price{98U};
            terminal_fill.cumulative_quantity = Quantity{4U};
            terminal_fill.leaves_quantity = Quantity{};
            assert(restarted.publish(ExecutionReportEvent{terminal_fill}));
            assert(restarted.complete_recovery());
            assert(!restarted.recovery_pending());
        }

        std::filesystem::remove(obligation_path, ignored);
        std::filesystem::remove(obligation_path.string() + ".lock", ignored);
        std::filesystem::remove(obligation_path.string() + ".checkpoint", ignored);
    }

    {
        // Uncertain commit outcome (exception thrown after underlying FRAM commit)
        // reopens committed bytes and latches fail_stopped cleanly.
        class UncertainCommitLog final : public recorder::ICommitLog {
        public:
            explicit UncertainCommitLog(std::span<std::byte> storage)
                : inner_(storage, 128U, 64U, false) {}

            std::atomic<bool> fail_after_commit{false};

            [[nodiscard]] recorder::CommitStatus try_commit_sync(
                const recorder::DurabilityLane lane,
                const std::uint64_t producer_sequence,
                const std::uint64_t leadership_epoch,
                const std::uint64_t configuration_generation,
                const std::span<const std::byte> intent_bytes,
                recorder::CommitReceipt& receipt) noexcept override {
                const auto status = inner_.try_commit_sync(
                    lane,
                    producer_sequence,
                    leadership_epoch,
                    configuration_generation,
                    intent_bytes,
                    receipt);
                if (fail_after_commit.load(std::memory_order_acquire) &&
                    status == recorder::CommitStatus::Committed &&
                    intent_bytes.size() >= 4U &&
                    intent_bytes[0] == std::byte{'S'} &&
                    intent_bytes[1] == std::byte{'X'} &&
                    intent_bytes[2] == std::byte{'T'} &&
                    intent_bytes[3] == std::byte{1U}) {
                    // Simulate SPI readback timeout/mismatch after FRAM committed SXT\x01.
                    receipt.commit_seq = 0U;
                }
                return status;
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
                return inner_.metadata();
            }

        private:
            recorder::RingFramCommitLog inner_;
        };

        std::vector<std::byte> medium(2048U * recorder::kRingFramSlotBytes);
        auto uncertain = std::make_unique<UncertainCommitLog>(medium);
        auto* raw_uncertain = uncertain.get();
        SorRuntime runtime(configuration({}), runtime_test_wire_factory(), std::move(uncertain));
        publish_live(runtime);
        assert(runtime.complete_recovery());

        raw_uncertain->fail_after_commit.store(true, std::memory_order_release);
        const ParentOrder order_uncertain{
            ParentOrderId{620U}, InstrumentId{7U}, Side::Buy,
            Quantity{2U}, Price{100U}, RoutingIntent::AggressiveIOC};
        const auto receipt = runtime.submit(order_uncertain);
        assert(!receipt.accepted());
        assert(receipt.error == CommandError::JournalFailure);
        assert(runtime.failed());
        assert(!runtime.poll_egress(VenueId{1U}).has_value());
        // Reopened committed bytes reflect the batch that actually landed in FRAM.
        assert(runtime.inspect().parents.size() == 1U);
    }

    {
        // Incompatible persisted runtime_state_version (v1) fails closed with IncompatibleJournal.
        const auto v1_path =
            std::filesystem::temp_directory_path() / "sorx-runtime-old-v1.journal";
        std::filesystem::remove(v1_path, ignored);
        std::filesystem::remove(v1_path.string() + ".lock", ignored);
        std::filesystem::remove(v1_path.string() + ".checkpoint", ignored);

        const auto cfg = configuration(v1_path);
        {
            persistence::JournalHeader header;
            header.schema_version = cfg.validated.schema_version;
            header.account_context = cfg.validated.account_id;
            for (std::size_t i = 0U; i < header.route_critical_hash.size(); ++i) {
                header.route_critical_hash[i] =
                    static_cast<std::byte>(cfg.validated.route_critical_hash[i]);
            }
            persistence::Journal raw_journal(v1_path, header);
            const std::array<std::byte, 8U> fake_v1_payload{
                std::byte{0x53}, std::byte{0x58}, std::byte{0x52}, std::byte{0x53},
                std::byte{0x00}, std::byte{0x01}, std::byte{0x00}, std::byte{0x00}};
            const std::array<persistence::RecordView, 1U> records{{
                persistence::RecordView{2'000U, 1U, 1U, fake_v1_payload},
            }};
            static_cast<void>(raw_journal.append_views(records));
        }

        bool caught_incompatible = false;
        try {
            SorRuntime incompatible(cfg, runtime_test_wire_factory());
            static_cast<void>(incompatible);
        } catch (const persistence::IncompatibleJournal&) {
            caught_incompatible = true;
        }
        assert(caught_incompatible);

        std::filesystem::remove(v1_path, ignored);
        std::filesystem::remove(v1_path.string() + ".lock", ignored);
        std::filesystem::remove(v1_path.string() + ".checkpoint", ignored);

        // Also test v2 journal record failing closed with IncompatibleJournal.
        {
            persistence::JournalHeader header;
            header.schema_version = cfg.validated.schema_version;
            header.account_context = cfg.validated.account_id;
            for (std::size_t i = 0U; i < header.route_critical_hash.size(); ++i) {
                header.route_critical_hash[i] =
                    static_cast<std::byte>(cfg.validated.route_critical_hash[i]);
            }
            persistence::Journal raw_journal(v1_path, header);
            const std::array<std::byte, 8U> fake_v2_payload{
                std::byte{0x53}, std::byte{0x58}, std::byte{0x52}, std::byte{0x53},
                std::byte{0x00}, std::byte{0x02}, std::byte{0x00}, std::byte{0x00}};
            const std::array<persistence::RecordView, 1U> records{{
                persistence::RecordView{2'000U, 2U, 1U, fake_v2_payload},
            }};
            static_cast<void>(raw_journal.append_views(records));
        }
        bool caught_incompatible_v2 = false;
        try {
            SorRuntime incompatible(cfg, runtime_test_wire_factory());
            static_cast<void>(incompatible);
        } catch (const persistence::IncompatibleJournal&) {
            caught_incompatible_v2 = true;
        }
        assert(caught_incompatible_v2);
        std::filesystem::remove(v1_path, ignored);
        std::filesystem::remove(v1_path.string() + ".lock", ignored);
        std::filesystem::remove(v1_path.string() + ".checkpoint", ignored);

        // Also test checkpoint v1 payload failing closed with IncompatibleJournal.
        {
            persistence::JournalHeader header;
            header.schema_version = cfg.validated.schema_version;
            header.account_context = cfg.validated.account_id;
            for (std::size_t i = 0U; i < header.route_critical_hash.size(); ++i) {
                header.route_critical_hash[i] =
                    static_cast<std::byte>(cfg.validated.route_critical_hash[i]);
            }
            persistence::Journal raw_journal(v1_path, header);
            const std::array<std::byte, 8U> fake_v1_payload{
                std::byte{0x53}, std::byte{0x58}, std::byte{0x52}, std::byte{0x53},
                std::byte{0x00}, std::byte{0x01}, std::byte{0x00}, std::byte{0x00}};
            const std::array<persistence::RecordView, 1U> records{{
                persistence::RecordView{2'000U, 3U, 1U, fake_v1_payload},
            }};
            const auto committed = raw_journal.append_views(records);
            persistence::CheckpointWriter writer(
                std::filesystem::path{v1_path.string() + ".checkpoint"}, header);
            writer.write(committed.last_record_id, committed.batch_id, fake_v1_payload);
        }
        bool caught_incompatible_checkpoint = false;
        try {
            SorRuntime incompatible(cfg, runtime_test_wire_factory());
            static_cast<void>(incompatible);
        } catch (const persistence::IncompatibleJournal&) {
            caught_incompatible_checkpoint = true;
        }
        assert(caught_incompatible_checkpoint);

        std::filesystem::remove(v1_path, ignored);
        std::filesystem::remove(v1_path.string() + ".lock", ignored);
        std::filesystem::remove(v1_path.string() + ".checkpoint", ignored);
    }

    // 8-key public-runtime capacity gate: single 5-lot child + file/FRAM restart,
    // and split siblings sharing the 8-key pool.
    for (const bool use_fram : {false, true}) {
        const auto pool_path = use_fram
            ? std::filesystem::path{}
            : (std::filesystem::temp_directory_path() / "sorx-runtime-8key-gate.journal");
        if (!use_fram) {
            std::filesystem::remove(pool_path, ignored);
            std::filesystem::remove(pool_path.string() + ".lock", ignored);
            std::filesystem::remove(pool_path.string() + ".checkpoint", ignored);
            std::filesystem::remove(pool_path.string() + ".checkpoint.tmp", ignored);
        }
        std::vector<std::byte> fram_medium(2048U * recorder::kRingFramSlotBytes);
        const auto make_log = [&](const bool reopen) -> std::unique_ptr<recorder::ICommitLog> {
            if (!use_fram) return nullptr;
            return std::make_unique<recorder::RingFramCommitLog>(
                fram_medium, 128U, 64U, reopen);
        };

        auto make_cfg = [&] {
            auto cfg = configuration(pool_path);
            cfg.validated.core.capacities.executions = 8U;
            cfg.validated.venues.front().cancel_egress_capacity = 8U;
            cfg.validated.venues.front().normal_egress_capacity = 8U;
            cfg.validated.route_critical_hash =
                config::compute_route_critical_hash(cfg.validated);
            cfg.validated.route_critical_hash_hex =
                config::sha256_hex(cfg.validated.route_critical_hash);
            return cfg;
        };

        ChildSnapshot live_child;
        std::string active_cancel_wire;
        adapters::NormalizedExecutionReport trade_one;
        {
            SorRuntime runtime(make_cfg(), runtime_test_wire_factory(), make_log(false));
            publish_live(runtime);
            assert(runtime.complete_recovery());

            // 5-lot GTC child reserves 5 + 1 ACK + 1 terminal = 7 of 8 keys.
            const ParentOrder five_lot{
                ParentOrderId{701U}, InstrumentId{7U}, Side::Buy,
                Quantity{5U}, Price{98U}, RoutingIntent::PassiveGTC};
            assert(runtime.submit(five_lot).accepted());
            auto snap = runtime.inspect();
            assert(snap.execution_dedup_capacity == 8U);
            assert(snap.execution_dedup_reserved == 7U);
            assert(snap.execution_dedup_occupied == 0U);

            // Oversized 2-lot sibling needs 4 keys > 1 unreserved: refused before wire!
            const ParentOrder oversized_sibling{
                ParentOrderId{702U}, InstrumentId{7U}, Side::Buy,
                Quantity{2U}, Price{98U}, RoutingIntent::PassiveGTC};
            const auto refused = runtime.submit(oversized_sibling);
            assert(!refused.accepted());
            assert(refused.error == CommandError::IngressSaturated);
            snap = runtime.inspect();
            assert(snap.execution_capacity_refusals == 1U);
            assert(snap.children.size() == 1U);

            const auto new_eff = runtime.poll_egress(VenueId{1U});
            assert(new_eff.has_value());
            assert(!runtime.poll_egress(VenueId{1U}).has_value());
            const auto& sent_new = std::get<DispatchNewEffect>(*new_eff).intent;
            assert(runtime.publish(LocalDispatchEvent{accepted_new(sent_new)}));

            // Interleave repeated Working statuses (more than unreserved slack!).
            for (int s = 1; s <= 4; ++s) {
                adapters::NormalizedExecutionReport working;
                working.venue = sent_new.venue;
                working.session_epoch = sent_new.session_epoch;
                working.wire_order_id = sent_new.wire_order_id;
                working.execution_id = "STAT-701-" + std::to_string(s);
                working.durable_report_key = working.execution_id;
                working.kind = adapters::ExecutionKind::Acknowledged;
                working.status = adapters::NormalizedOrderStatus::Working;
                working.cumulative_quantity = Quantity{};
                working.leaves_quantity = Quantity{5U};
                assert(runtime.publish(ExecutionReportEvent{working}));
            }

            // Distinct 1-lot trade #1 + #2.
            trade_one.venue = sent_new.venue;
            trade_one.session_epoch = sent_new.session_epoch;
            trade_one.wire_order_id = sent_new.wire_order_id;
            trade_one.execution_id = "TRD-701-1";
            trade_one.durable_report_key = "TRD-701-1";
            trade_one.kind = adapters::ExecutionKind::Trade;
            trade_one.status = adapters::NormalizedOrderStatus::PartiallyFilled;
            trade_one.last_quantity = Quantity{1U};
            trade_one.last_price = Price{98U};
            trade_one.cumulative_quantity = Quantity{1U};
            trade_one.leaves_quantity = Quantity{4U};
            assert(runtime.publish(ExecutionReportEvent{trade_one}));

            auto trade_two = trade_one;
            trade_two.execution_id = "TRD-701-2";
            trade_two.durable_report_key = "TRD-701-2";
            trade_two.cumulative_quantity = Quantity{2U};
            trade_two.leaves_quantity = Quantity{3U};
            assert(runtime.publish(ExecutionReportEvent{trade_two}));

            // Cancel reject followed by fresh cancel when unreserved slack == 0!
            assert(runtime.cancel(five_lot.id).accepted());
            const auto cxl_eff_1 = runtime.poll_egress(VenueId{1U});
            assert(cxl_eff_1.has_value());
            const auto& cxl_1 = std::get<DispatchCancelEffect>(*cxl_eff_1).intent;
            adapters::LocalDispatchResult cxl_1_ok;
            cxl_1_ok.child = cxl_1.child;
            cxl_1_ok.state = adapters::LocalDispatchState::AcceptedLocally;
            cxl_1_ok.kind = adapters::DispatchAttemptKind::Cancel;
            cxl_1_ok.attempt_id = cxl_1.dispatch_attempt_id;
            cxl_1_ok.venue = cxl_1.venue;
            cxl_1_ok.session_epoch = cxl_1.session_epoch;
            cxl_1_ok.wire_order_id = cxl_1.cancel_wire_order_id;
            assert(runtime.publish(LocalDispatchEvent{cxl_1_ok}));

            adapters::NormalizedExecutionReport cxl_rej;
            cxl_rej.venue = cxl_1.venue;
            cxl_rej.session_epoch = cxl_1.session_epoch;
            cxl_rej.wire_order_id = sent_new.wire_order_id;
            cxl_rej.cancel_wire_order_id = cxl_1.cancel_wire_order_id;
            cxl_rej.durable_report_key = "CXLREJ-701-1";
            cxl_rej.kind = adapters::ExecutionKind::CancelRejected;
            cxl_rej.status = adapters::NormalizedOrderStatus::Working;
            assert(runtime.publish(ExecutionReportEvent{cxl_rej}));

            // Delayed duplicate trade #1 does not double-book!
            assert(runtime.publish(ExecutionReportEvent{trade_one}));
            assert(runtime.inspect().parents.front().cumulative_filled == Quantity{2U});

            assert(runtime.cancel(five_lot.id).accepted());
            const auto cxl_eff_2 = runtime.poll_egress(VenueId{1U});
            assert(cxl_eff_2.has_value());
            const auto& cxl_2 = std::get<DispatchCancelEffect>(*cxl_eff_2).intent;
            active_cancel_wire = cxl_2.cancel_wire_order_id;
            assert(active_cancel_wire != cxl_1.cancel_wire_order_id);
            adapters::LocalDispatchResult cxl_2_ok = cxl_1_ok;
            cxl_2_ok.attempt_id = cxl_2.dispatch_attempt_id;
            cxl_2_ok.wire_order_id = active_cancel_wire;
            assert(runtime.publish(LocalDispatchEvent{cxl_2_ok}));

            snap = runtime.inspect();
            live_child = snap.children.front();
            assert(live_child.filled == Quantity{2U});
            assert(live_child.risk_reservation == Quantity{3U});
            assert(snap.execution_dedup_occupied == 4U);  // ACK-1, STAT-2, TRD-1, TRD-2
            assert(snap.execution_dedup_reserved == 4U);  // 3 remaining fill + 1 terminal
        }
        {
            SorRuntime restarted(make_cfg(), runtime_test_wire_factory(), make_log(true));
            publish_live(restarted);
            auto snap = restarted.inspect();
            assert(snap.execution_dedup_occupied == 4U);
            assert(snap.execution_dedup_reserved == 4U);
            assert(snap.children.front().risk_reservation == Quantity{3U});

            // Duplicate trade #1 after restart still dedupes!
            assert(restarted.publish(ExecutionReportEvent{trade_one}));
            assert(restarted.inspect().parents.front().cumulative_filled == Quantity{2U});

            // Genuine terminal Canceled books into its reserved terminal slot and zeroes risk!
            adapters::NormalizedExecutionReport terminal_cxl;
            terminal_cxl.venue = live_child.venue;
            terminal_cxl.session_epoch = live_child.session_epoch;
            terminal_cxl.wire_order_id = live_child.wire_order_id;
            terminal_cxl.execution_id = "TERM-CXL-701";
            terminal_cxl.durable_report_key = "TERM-CXL-701";
            terminal_cxl.kind = adapters::ExecutionKind::Canceled;
            terminal_cxl.status = adapters::NormalizedOrderStatus::Canceled;
            terminal_cxl.cumulative_quantity = Quantity{2U};
            terminal_cxl.leaves_quantity = Quantity{};
            assert(restarted.publish(ExecutionReportEvent{terminal_cxl}));
            assert(restarted.complete_recovery());

            snap = restarted.inspect();
            assert(snap.children.front().state == ChildState::Canceled);
            assert(snap.children.front().risk_reservation == Quantity{});
            assert(snap.parents.front().cumulative_filled == Quantity{2U});
            assert(snap.parents.front().explicit_remainder == Quantity{3U});
            assert(snap.execution_dedup_reserved == 0U);
            assert(snap.execution_dedup_occupied == 5U);
        }

        if (!use_fram) {
            std::filesystem::remove(pool_path, ignored);
            std::filesystem::remove(pool_path.string() + ".lock", ignored);
            std::filesystem::remove(pool_path.string() + ".checkpoint", ignored);
            std::filesystem::remove(pool_path.string() + ".checkpoint.tmp", ignored);
        }
    }

    {
        // Split siblings sharing an 8-key pool (2 venues: 2 lots + 2 lots = 4 + 4 = 8 keys).
        auto cfg = configuration({});
        cfg.validated.core.maximum_aggressive_venues = 2U;
        cfg.validated.core.capacities.executions = 8U;
        const VenueRiskLimit v2_limit{VenueId{2U}, true, Quantity{1'000U}};
        cfg.validated.core.risk.venues.push_back(v2_limit);
        cfg.validated.venues.front().normal_egress_capacity = 4U;
        cfg.validated.venues.front().cancel_egress_capacity = 4U;
        auto v2 = cfg.validated.venues.front();
        v2.id = VenueId{2U};
        v2.name = "VENUE_2";
        v2.risk = v2_limit;
        v2.market_data_channel_id = ChannelId{2U};
        v2.market_data_session_identity = "MD-SESSION-2";
        v2.order_entry_session_identity = "OE-SESSION-2";
        v2.target_comp_id = "MOCKX2";
        cfg.validated.venues.push_back(v2);
        auto r2 = cfg.validated.routes.front();
        r2.venue = VenueId{2U};
        r2.venue_name = "VENUE_2";
        r2.wire_symbol = "ALPHA_2";
        r2.aggressive_priority = 2U;
        cfg.validated.routes.push_back(r2);
        cfg.validated.route_critical_hash =
            config::compute_route_critical_hash(cfg.validated);
        cfg.validated.route_critical_hash_hex =
            config::sha256_hex(cfg.validated.route_critical_hash);

        std::vector<std::byte> split_fram(2048U * recorder::kRingFramSlotBytes);
        SorRuntime split_rt(
            cfg,
            runtime_test_wire_factory(true),
            std::make_unique<recorder::RingFramCommitLog>(split_fram, 128U, 64U, false));

        auto publish_venue = [&](const VenueId v, const Quantity ask_qty) {
            assert(split_rt.publish(OrderEntrySessionEvent{v, 1U, OrderEntryState::Ready}));
            auto view = live_view();
            view.venue = v;
            view.book->venue = v;
            view.book->channel = ChannelId{v.value()};
            view.book->asks[0].quantity = ask_qty;
            assert(split_rt.publish(RuntimeViewPublishedEvent{InstrumentId{7U}, view}));
        };
        publish_venue(VenueId{1U}, Quantity{3U});
        publish_venue(VenueId{2U}, Quantity{3U});
        assert(split_rt.complete_recovery());

        // 5-lot IOC splits 3 + 2 -> needs (3+2) + (2+2) = 9 keys > 8: refused all-or-nothing!
        const auto split_refused = split_rt.submit({
            ParentOrderId{801U}, InstrumentId{7U}, Side::Buy,
            Quantity{5U}, Price{100U}, RoutingIntent::AggressiveIOC});
        assert(!split_refused.accepted());
        assert(split_refused.error == CommandError::IngressSaturated);
        assert(split_rt.inspect().children.empty());

        // Re-publish 2 lots on Venue 1 so 4-lot IOC splits 2 + 2 -> needs 4 + 4 = 8 keys == 8!
        publish_venue(VenueId{1U}, Quantity{2U});
        assert(split_rt.submit({
            ParentOrderId{802U}, InstrumentId{7U}, Side::Buy,
            Quantity{4U}, Price{100U}, RoutingIntent::AggressiveIOC}).accepted());
        auto snap = split_rt.inspect();
        assert(snap.children.size() == 2U);
        assert(snap.execution_dedup_reserved == 8U);

        for (const VenueId v : {VenueId{1U}, VenueId{2U}}) {
            const auto eff = split_rt.poll_egress(v);
            assert(eff.has_value());
            const auto& intent = std::get<DispatchNewEffect>(*eff).intent;
            assert(split_rt.publish(LocalDispatchEvent{accepted_new(intent)}));
            adapters::NormalizedExecutionReport fill;
            fill.venue = v;
            fill.session_epoch = 1U;
            fill.wire_order_id = intent.wire_order_id;
            fill.execution_id = "SPLIT-FILL-" + std::to_string(v.value());
            fill.durable_report_key = fill.execution_id;
            fill.kind = adapters::ExecutionKind::Trade;
            fill.status = adapters::NormalizedOrderStatus::Filled;
            fill.last_quantity = Quantity{2U};
            fill.last_price = Price{100U};
            fill.cumulative_quantity = Quantity{2U};
            fill.leaves_quantity = Quantity{};
            assert(split_rt.publish(ExecutionReportEvent{fill}));
        }
        snap = split_rt.inspect();
        assert(snap.parents.front().state == ParentState::Filled);
        assert(snap.parents.front().cumulative_filled == Quantity{4U});
        assert(snap.execution_dedup_reserved == 0U);
        assert(snap.execution_dedup_occupied == 2U);
    }

    {
        // B4 gate: Degraded x 2 -> failure invalidation -> FIX reconnect.
        // Publisher sequence (1 -> 2) is decoupled from internal slot generation
        // (1 -> 2 -> 3 -> 4 -> 5), keeping Venue 1 fail-closed across reconnect
        // while healthy Venue 2 remains eligible.
        auto cfg = configuration({});
        cfg.validated.core.maximum_aggressive_venues = 2U;
        const VenueRiskLimit v2_limit{VenueId{2U}, true, Quantity{1'000U}};
        cfg.validated.core.risk.venues.push_back(v2_limit);
        cfg.validated.venues.front().normal_egress_capacity = 4U;
        cfg.validated.venues.front().cancel_egress_capacity = 4U;
        auto v2 = cfg.validated.venues.front();
        v2.id = VenueId{2U};
        v2.name = "VENUE_2";
        v2.risk = v2_limit;
        v2.market_data_channel_id = ChannelId{2U};
        v2.market_data_session_identity = "MD-SESSION-2";
        v2.order_entry_session_identity = "OE-SESSION-2";
        v2.target_comp_id = "MOCKX2";
        cfg.validated.venues.push_back(v2);
        auto r2 = cfg.validated.routes.front();
        r2.venue = VenueId{2U};
        r2.venue_name = "VENUE_2";
        r2.wire_symbol = "ALPHA_2";
        r2.aggressive_priority = 2U;
        cfg.validated.routes.push_back(r2);
        cfg.validated.route_critical_hash =
            config::compute_route_critical_hash(cfg.validated);
        cfg.validated.route_critical_hash_hex =
            config::sha256_hex(cfg.validated.route_critical_hash);

        std::vector<std::byte> flap_fram(2048U * recorder::kRingFramSlotBytes);
        SorRuntime rt(
            cfg,
            runtime_test_wire_factory(true),
            std::make_unique<recorder::RingFramCommitLog>(flap_fram, 128U, 64U, false));

        auto make_venue_view = [](const VenueId v, const std::uint64_t pub_gen,
                                  const Price ask_px, const bool live_md) {
            CandidateRuntimeView view;
            view.venue = v;
            view.adjacency_generation = pub_gen;
            view.conversion_compatible = true;
            if (live_md) {
                md::BookView b;
                b.venue = v;
                b.channel = ChannelId{v.value()};
                b.profile = ProfileId{1U};
                b.instrument = InstrumentId{7U};
                b.feed_session_epoch = 1U;
                b.recovery_generation = pub_gen;
                b.view_generation = pub_gen;
                b.last_applied_sequence = pub_gen * 10U;
                b.next_sequence = b.last_applied_sequence + 1U;
                b.local_receive_time_ns = 10U;
                b.local_publication_time_ns = 11U;
                b.feed_state = MarketDataState::Live;
                b.trading_state = InstrumentState::Trading;
                assert(b.push_bid(md::Level{Price{ask_px.units - 1}, Quantity{10U}, 1U}));
                assert(b.push_ask(md::Level{ask_px, Quantity{10U}, 1U}));
                view.book = b;
                view.market_data_state = MarketDataState::Live;
                view.order_entry_state = OrderEntryState::Ready;
                view.egress_state = EgressState::Ready;
                view.instrument_state = InstrumentState::Trading;
                view.feed_sufficiently_fresh = true;
                view.risk_allowed = true;
            } else {
                view.market_data_state = MarketDataState::Failed;
                view.order_entry_state = OrderEntryState::Degraded;
                view.egress_state = EgressState::Congested;
                view.instrument_state = InstrumentState::Unknown;
                view.feed_sufficiently_fresh = false;
                view.risk_allowed = false;
            }
            return view;
        };

        // Startup: both venues at publisher_generation == 1 (Venue 1 cheaper at 99 vs Venue 2 at 100).
        assert(rt.publish(OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Ready}));
        assert(rt.publish(OrderEntrySessionEvent{VenueId{2U}, 1U, OrderEntryState::Ready}));
        assert(rt.publish(RuntimeViewPublishedEvent{
            InstrumentId{7U}, make_venue_view(VenueId{1U}, 1U, Price{99U}, true)}));
        assert(rt.publish(RuntimeViewPublishedEvent{
            InstrumentId{7U}, make_venue_view(VenueId{2U}, 1U, Price{100U}, true)}));
        assert(rt.complete_recovery());

        const ParentOrder probe_order{
            ParentOrderId{901U}, InstrumentId{7U}, Side::Buy,
            Quantity{3U}, Price{100U}, RoutingIntent::AggressiveIOC};
        auto initial_trace = rt.trace(probe_order);
        assert(initial_trace.decision.accepted());
        assert(initial_trace.decision.allocations.size() == 1U);
        assert(initial_trace.decision.allocations.front().venue == VenueId{1U});

        // Degrade Venue 1 twice (internal slot generation advances 1 -> 2 -> 3).
        assert(rt.publish(OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Degraded}));
        assert(rt.publish(OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Degraded}));

        // Venue 1 publishes failure invalidation at publisher_generation = 2 (< 3!).
        assert(rt.publish(RuntimeViewPublishedEvent{
            InstrumentId{7U}, make_venue_view(VenueId{1U}, 2U, Price{99U}, false)}));

        // Venue 1 FIX reconnects (OrderEntryState::Ready on epoch 2): stale pre-failure book
        // must NOT be re-exposed; Venue 1 stays ineligible while Venue 2 stays eligible!
        assert(rt.publish(OrderEntrySessionEvent{VenueId{1U}, 2U, OrderEntryState::Ready}));
        auto reconnected_trace = rt.trace(probe_order);
        assert(reconnected_trace.decision.accepted());
        assert(reconnected_trace.decision.allocations.size() == 1U);
        assert(reconnected_trace.decision.allocations.front().venue == VenueId{2U});
        assert(std::any_of(
            reconnected_trace.decision.exclusions.begin(),
            reconnected_trace.decision.exclusions.end(),
            [](const CandidateExclusion& ex) { return ex.venue == VenueId{1U}; }));

        // Fresh market data on Venue 1 (publisher_generation = 3) restores eligibility.
        assert(rt.publish(RuntimeViewPublishedEvent{
            InstrumentId{7U}, make_venue_view(VenueId{1U}, 3U, Price{99U}, true)}));
        auto recovered_trace = rt.trace(probe_order);
        assert(recovered_trace.decision.accepted());
        assert(recovered_trace.decision.allocations.front().venue == VenueId{1U});
    }

    // Issue #37: Supplied + automatic coordinator timestamps, backwards rejection
    // before mutation, live runtime.trace(order) freshness, and v2 journal audit
    // extraction + offline finite-quote-age transcript replay.
    {
        const auto ts_path = std::filesystem::temp_directory_path() /
            "sorx-runtime-issue37-timestamps.journal";
        std::filesystem::remove(ts_path, ignored);
        std::filesystem::remove(ts_path.string() + ".lock", ignored);
        std::filesystem::remove(ts_path.string() + ".checkpoint", ignored);

        const auto cfg = configuration(ts_path);
        constexpr std::uint64_t kFiniteQuoteAgeNs = 5'000'000ULL;  // 5 ms
        std::string committed_wire_id;
        std::vector<std::byte> expected_core_final_state;

        const auto host_now_ns = []() -> std::uint64_t {
            const auto raw = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            return raw <= 0 ? 1U : static_cast<std::uint64_t>(raw);
        };
        constexpr std::uint64_t kClampingLeadNs = 3'600'000'000'000ULL;  // 1 hour
        std::uint64_t t_base = 0U;
        {
            SorRuntime rt(cfg, runtime_test_wire_factory());
            // Anchor t_base well ahead of real steady_clock after runtime startup so
            // automatic coordinator timestamps deterministically exercise clamping
            // >= last_observation_time_ns even under virtualized CI disk flush stalls.
            t_base = host_now_ns() + kClampingLeadNs;
            // Supplied timestamp on session event, followed by EQUAL supplied timestamp
            // on finite-age market-data publication.
            assert(rt.publish(
                OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Ready},
                t_base));
            auto finite_view = live_view();
            finite_view.book->local_receive_time_ns = t_base;
            finite_view.book->local_publication_time_ns = t_base;
            finite_view.maximum_quote_age_ns = kFiniteQuoteAgeNs;
            assert(rt.publish(
                RuntimeViewPublishedEvent{InstrumentId{7U}, finite_view},
                t_base));
            assert(rt.complete_recovery());

            const auto seq_after_recovery = rt.inspect().last_ingress_sequence;
            const ParentOrder backwards_order{
                ParentOrderId{950U},
                InstrumentId{7U},
                Side::Buy,
                Quantity{2U},
                Price{100U},
                RoutingIntent::AggressiveIOC,
            };
            // Backwards supplied timestamp must be rejected before mutation.
            const auto backwards_receipt = rt.submit(backwards_order, t_base - 1ULL);
            assert(!backwards_receipt.accepted());
            assert(backwards_receipt.error == CommandError::InvalidCommand);
            assert(backwards_receipt.ingress_sequence == 0U);
            assert(rt.inspect().last_ingress_sequence == seq_after_recovery);

            // Live runtime.trace(order) checks freshness "now" (clamped >= t_base, within 5 ms).
            const ParentOrder live_order{
                ParentOrderId{951U},
                InstrumentId{7U},
                Side::Buy,
                Quantity{4U},
                Price{100U},
                RoutingIntent::AggressiveIOC,
            };
            assert(rt.trace(live_order).decision.accepted());

            // Automatic coordinator timestamp (0U) after supplied t_base succeeds.
            const auto accepted_receipt = rt.submit(live_order);
            assert(accepted_receipt.accepted());
            const auto polled = rt.poll_egress(VenueId{1U});
            assert(polled.has_value());
            const auto& sent = std::get<DispatchNewEffect>(*polled).intent;
            committed_wire_id = sent.wire_order_id;
            assert(rt.publish(LocalDispatchEvent{accepted_new(sent)}));

            adapters::NormalizedExecutionReport fill_rep;
            fill_rep.venue = VenueId{1U};
            fill_rep.session_epoch = 1U;
            fill_rep.wire_order_id = sent.wire_order_id;
            fill_rep.execution_id = "EXEC-37-1";
            fill_rep.durable_report_key = fill_rep.execution_id;
            fill_rep.kind = adapters::ExecutionKind::Trade;
            fill_rep.status = adapters::NormalizedOrderStatus::Filled;
            fill_rep.last_quantity = Quantity{4U};
            fill_rep.last_price = Price{100U};
            fill_rep.cumulative_quantity = Quantity{4U};
            fill_rep.leaves_quantity = Quantity{};
            assert(rt.publish(ExecutionReportEvent{fill_rep}));
            assert(rt.inspect().parents.front().state == ParentState::Filled);

            // Advance supplied time beyond maximum_quote_age_ns via a harmless session
            // republication, then verify live runtime.trace(order) observes StaleBook!
            assert(rt.publish(
                OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Ready},
                t_base + kFiniteQuoteAgeNs + 10ULL));
            const ParentOrder post_expiry_probe{
                ParentOrderId{952U},
                InstrumentId{7U},
                Side::Buy,
                Quantity{2U},
                Price{100U},
                RoutingIntent::AggressiveIOC,
            };
            const auto expired_trace = rt.trace(post_expiry_probe);
            assert(!expired_trace.decision.accepted());
            assert(!expired_trace.decision.exclusions.empty());
            assert(expired_trace.decision.exclusions.front().reason ==
                   CandidateExclusionReason::StaleBook);
        }

        // Read actual committed journal records, decode every input DeterministicRecord
        // (version 2), and replay offline after real host clock sleeps past 5 ms.
        persistence::JournalHeader header;
        header.schema_version = cfg.validated.schema_version;
        header.account_context = cfg.validated.account_id;
        for (std::size_t i = 0U; i < header.route_critical_hash.size(); ++i) {
            header.route_critical_hash[i] =
                static_cast<std::byte>(cfg.validated.route_critical_hash[i]);
        }
        const auto replayed_journal =
            persistence::Journal(ts_path, header).replay();
        std::vector<CoreEvent> extracted_events;
        bool saw_runtime_view_record = false;
        bool saw_exec_report_record = false;
        std::uint64_t previous_obs_ns = 0U;
        for (const auto& rec : replayed_journal.records) {
            if (rec.type >= 2'000U) continue;
            assert(rec.version == kDeterministicRecordVersion);
            const auto decoded = CoreEventTranscriptCodec::decode_audit_record(
                rec.type, rec.version, rec.core_ingress_sequence, rec.payload);
            if (!decoded.has_value()) continue;
            assert(decoded->observation_time_ns > 0U);
            assert(decoded->observation_time_ns >= previous_obs_ns);
            previous_obs_ns = decoded->observation_time_ns;
            if (rec.type == static_cast<std::uint16_t>(
                                DeterministicRecordKind::RuntimeViewPublished)) {
                assert(std::holds_alternative<RuntimeViewPublishedEvent>(
                    decoded->payload));
                saw_runtime_view_record = true;
            }
            if (rec.type == static_cast<std::uint16_t>(
                                DeterministicRecordKind::ExecutionReportObserved)) {
                assert(std::holds_alternative<ExecutionReportEvent>(
                    decoded->payload));
                saw_exec_report_record = true;
            }
            extracted_events.push_back(*decoded);
        }
        assert(saw_runtime_view_record && saw_exec_report_record);
        assert(!extracted_events.empty());

        std::this_thread::sleep_for(std::chrono::milliseconds{15});

        RouteRib rib;
        std::vector<RouteValidationError> rib_errors;
        assert(rib.replace_all(cfg.validated.routes, rib_errors));
        FibCompiler compiler;
        const auto fib = compiler.compile(rib);
        detail::EmbeddedForwarder offline_core(
            cfg.validated.core, fib, runtime_test_wire_factory());
        offline_core.begin_recovery();
        const auto encoded_transcript =
            CoreEventTranscriptCodec::encode(extracted_events);
        const auto replay_image =
            CoreTranscriptReplay::run_encoded(offline_core, encoded_transcript);
        assert(!replay_image.final_state.empty());
        const auto offline_snap = offline_core.snapshot();
        assert(offline_snap.parents.size() == 1U);
        assert(offline_snap.parents.front().state == ParentState::Filled);
        assert(offline_snap.parents.front().cumulative_filled == Quantity{4U});
        assert(offline_snap.children.size() == 1U);
        assert(offline_snap.children.front().wire_order_id == committed_wire_id);
        assert(offline_snap.children.front().risk_reservation == Quantity{});

        std::filesystem::remove(ts_path, ignored);
        std::filesystem::remove(ts_path.string() + ".lock", ignored);
        std::filesystem::remove(ts_path.string() + ".checkpoint", ignored);
    }

    // Issue #36 regression: verify multi-rotation SBP2 packed bases + SRD2
    // incremental section deltas across RingFRAM and FileJournal (.checkpoint
    // + trailing SRD2 deltas, plus checkpoint-deleted full journal replay).
    for (const bool use_fram : {false, true}) {
        const auto inc_path = use_fram
            ? std::filesystem::path{}
            : (std::filesystem::temp_directory_path() / "sorx-runtime-inc-srd2.journal");
        if (!use_fram) {
            std::filesystem::remove(inc_path, ignored);
            std::filesystem::remove(inc_path.string() + ".lock", ignored);
            std::filesystem::remove(inc_path.string() + ".checkpoint", ignored);
        }

        auto make_inc_cfg = [&]() {
            auto cfg = configuration(inc_path);
            cfg.checkpoint_interval_batches = 4U;  // Leave trailing SRD2 deltas past .checkpoint
            cfg.validated.core.capacities.parents = 4U;
            cfg.validated.core.capacities.completed_parents = 32U;
            cfg.validated.core.capacities.archived_children = 32U;
            cfg.validated.core.capacities.executions = 64U;
            cfg.validated.core.capacities.audit_payload_bytes = 2048U;
            cfg.validated.venues.front().normal_egress_capacity = 8U;
            cfg.validated.venues.front().cancel_egress_capacity = 8U;
            cfg.validated.route_critical_hash =
                config::compute_route_critical_hash(cfg.validated);
            cfg.validated.route_critical_hash_hex =
                config::sha256_hex(cfg.validated.route_critical_hash);
            return cfg;
        };

        constexpr std::size_t kFramSlots = 200U;
        std::vector<std::byte> fram_storage(kFramSlots * recorder::kRingFramSlotBytes);
        auto open_fram = [&](const bool recover) -> std::unique_ptr<recorder::ICommitLog> {
            if (!use_fram) return nullptr;
            return std::make_unique<recorder::RingFramCommitLog>(
                fram_storage, 24U, 16U, recover);
        };

        ChildOrderId resting_child_id{};
        std::string resting_wire_id;
        std::uint64_t pre_crash_seq = 0U;
        {
            SorRuntime runtime(make_inc_cfg(), runtime_test_wire_factory(), open_fram(false));
            publish_live(runtime);
            assert(runtime.complete_recovery());

            // Complete 12 IOC orders (including 2-fill partial->terminal lifecycles)
            // to wrap the 4-slot parent table 3x and rotate FRAM SBP2 bases.
            for (std::uint64_t id_num = 1U; id_num <= 12U; ++id_num) {
                const ParentOrder ioc{
                    ParentOrderId{900U + id_num}, InstrumentId{7U}, Side::Buy,
                    Quantity{2U}, Price{100U}, RoutingIntent::AggressiveIOC};
                assert(runtime.submit(ioc).accepted());
                const auto eff = runtime.poll_egress(VenueId{1U});
                assert(eff.has_value());
                const auto& sent = std::get<DispatchNewEffect>(*eff).intent;
                assert(runtime.publish(LocalDispatchEvent{accepted_new(sent)}));

                adapters::NormalizedExecutionReport part;
                part.venue = sent.venue;
                part.session_epoch = sent.session_epoch;
                part.wire_order_id = sent.wire_order_id;
                part.execution_id = "INC-PART-" + std::to_string(id_num);
                part.durable_report_key = part.execution_id;
                part.kind = adapters::ExecutionKind::Trade;
                part.status = adapters::NormalizedOrderStatus::PartiallyFilled;
                part.last_quantity = Quantity{1U};
                part.last_price = Price{100U};
                part.cumulative_quantity = Quantity{1U};
                part.leaves_quantity = Quantity{1U};
                assert(runtime.publish(ExecutionReportEvent{std::move(part)}));

                adapters::NormalizedExecutionReport done;
                done.venue = sent.venue;
                done.session_epoch = sent.session_epoch;
                done.wire_order_id = sent.wire_order_id;
                done.execution_id = "INC-FILL-" + std::to_string(id_num);
                done.durable_report_key = done.execution_id;
                done.kind = adapters::ExecutionKind::Trade;
                done.status = adapters::NormalizedOrderStatus::Filled;
                done.last_quantity = Quantity{1U};
                done.last_price = Price{100U};
                done.cumulative_quantity = Quantity{2U};
                done.leaves_quantity = Quantity{};
                assert(runtime.publish(ExecutionReportEvent{std::move(done)}));
            }

            // Leave 1 partially filled working PassiveGTC order open across restart.
            const ParentOrder resting{
                ParentOrderId{999U}, InstrumentId{7U}, Side::Buy,
                Quantity{3U}, Price{98U}, RoutingIntent::PassiveGTC};
            assert(runtime.submit(resting).accepted());
            const auto eff = runtime.poll_egress(VenueId{1U});
            assert(eff.has_value());
            const auto& sent = std::get<DispatchNewEffect>(*eff).intent;
            resting_child_id = sent.child;
            resting_wire_id = sent.wire_order_id;
            assert(runtime.publish(LocalDispatchEvent{accepted_new(sent)}));

            adapters::NormalizedExecutionReport ack_part;
            ack_part.venue = sent.venue;
            ack_part.session_epoch = sent.session_epoch;
            ack_part.wire_order_id = sent.wire_order_id;
            ack_part.execution_id = "INC-REST-PART";
            ack_part.durable_report_key = ack_part.execution_id;
            ack_part.kind = adapters::ExecutionKind::Trade;
            ack_part.status = adapters::NormalizedOrderStatus::PartiallyFilled;
            ack_part.last_quantity = Quantity{1U};
            ack_part.last_price = Price{98U};
            ack_part.cumulative_quantity = Quantity{1U};
            ack_part.leaves_quantity = Quantity{2U};
            assert(runtime.publish(ExecutionReportEvent{std::move(ack_part)}));

            const auto snap = runtime.inspect();
            assert(snap.parents.size() == 13U);
            assert(snap.execution_dedup_occupied == 25U);
            pre_crash_seq = snap.last_ingress_sequence;
        }

        // Directly inspect committed records to confirm SBP2 (on RingFRAM) and SRD2 deltas on wire!
        {
            const auto cfg = make_inc_cfg();
            persistence::JournalHeader hdr{};
            hdr.schema_version = cfg.validated.schema_version;
            std::memcpy(
                hdr.route_critical_hash.data(),
                cfg.validated.route_critical_hash.data(),
                hdr.route_critical_hash.size());
            hdr.account_context = cfg.validated.account_id;
            auto verify_log = open_fram(true);
            if (use_fram) {
                // High water well past kFramSlots proves the circular FRAM ring
                // wrapped and rotated sealed SBP2 bases over retired slots.
                assert(verify_log->durable_high_water() > kFramSlots);
                assert(!verify_log->metadata().retained.empty);
                assert(verify_log->metadata().retained.first_commit_seq > 1U);
            }
            persistence::TransitionJournal inspector(inc_path, hdr, std::move(verify_log));
            const auto replayed = inspector.replay();
            bool saw_base = false;
            bool saw_srd2 = false;
            for (const auto& rec : replayed.records) {
                if (use_fram && rec.type == 2002U) {
                    assert(rec.payload.size() >= 4U);
                    assert(support::get_be32(rec.payload.data()) == 0x53425032U);  // "SBP2"
                    saw_base = true;
                } else if (!use_fram && rec.type == 2000U) {
                    assert(rec.payload.size() >= 4U);
                    assert(support::get_be32(rec.payload.data()) == 0x53585253U);  // "SXRS"
                    saw_base = true;
                } else if (rec.type == 2001U) {
                    assert(rec.payload.size() >= 4U);
                    assert(support::get_be32(rec.payload.data()) == 0x53524432U);  // "SRD2"
                    saw_srd2 = true;
                }
            }
            assert(saw_base && saw_srd2);
        }

        // Restart #1 (uses .checkpoint + trailing SRD2 deltas on FileJournal, or SBP2 + SRD2 on RingFRAM).
        {
            SorRuntime recovered(make_inc_cfg(), runtime_test_wire_factory(), open_fram(true));
            assert(recovered.recovery_pending());
            const auto snap = recovered.inspect();
            assert(snap.parents.size() == 13U);
            assert(snap.execution_dedup_occupied == 25U);
            assert(snap.last_ingress_sequence > pre_crash_seq);

            // Reconcile the open 2-lot remainder as TerminalCanceled (1 lot filled), complete recovery, and verify 0 open risk.
            assert(recovered.publish(ReconciliationEvent{
                resting_child_id,
                ReconciliationDisposition::TerminalCanceled,
                Quantity{1U},
            }));
            publish_live(recovered);
            assert(recovered.complete_recovery());
            const auto settled = recovered.inspect();
            for (const auto& ch : settled.children) {
                assert(ch.risk_reservation == Quantity{});
            }
        }

        // Restart #2 on FileJournal after removing .checkpoint: replays full SRD2 chain from record #1!
        if (!use_fram) {
            std::filesystem::remove(inc_path.string() + ".checkpoint", ignored);
            SorRuntime from_raw_deltas(make_inc_cfg(), runtime_test_wire_factory(), nullptr);
            const auto snap = from_raw_deltas.inspect();
            assert(snap.parents.size() == 13U);
            assert(snap.execution_dedup_occupied == 25U);
            for (const auto& p : snap.parents) {
                if (p.order.id == ParentOrderId{999U}) {
                    assert(p.state == ParentState::Canceled);
                    assert(p.cumulative_filled == Quantity{1U});
                } else {
                    assert(p.state == ParentState::Filled);
                    assert(p.cumulative_filled == Quantity{2U});
                }
            }
            std::filesystem::remove(inc_path, ignored);
            std::filesystem::remove(inc_path.string() + ".lock", ignored);
            std::filesystem::remove(inc_path.string() + ".checkpoint", ignored);
        }
    }

    // Issue #38 regression:
    // 1. !has_durable_base rollback when initial startup base exceeds bounded FRAM normal lane.
    {
        std::vector<std::byte> tiny_fram(4U * recorder::kRingFramSlotBytes);
        auto tiny_log = std::make_unique<recorder::RingFramCommitLog>(
            tiny_fram, 2U, 1U, false);
        bool threw_startup_io = false;
        try {
            SorRuntime undersized(
                configuration({}), runtime_test_wire_factory(), std::move(tiny_log));
        } catch (const persistence::JournalIoError&) {
            threw_startup_io = true;
        }
        assert(threw_startup_io);
    }

    // 2. Bounded RingFRAM Normal-lane saturation rollback across RuntimeViewPublishedEvent,
    // OrderEntrySessionEvent, and CandidateTablePublishedEvent (set_venue_admin), preserving
    // priority Cancel/Reconciliation lane progress and FibCompiler revision-reuse coherency.
    {
        auto make_two_venue_cfg = []() {
            auto cfg = configuration({});
            cfg.validated.core.maximum_aggressive_venues = 2U;
            cfg.validated.core.capacities.parents = 16U;
            cfg.validated.core.capacities.completed_parents = 32U;
            cfg.validated.core.capacities.archived_children = 32U;
            cfg.validated.core.capacities.executions = 128U;
            cfg.validated.core.capacities.audit_payload_bytes = 1024U;
            cfg.validated.venues.front().normal_egress_capacity = 16U;
            cfg.validated.venues.front().cancel_egress_capacity = 16U;
            cfg.validated.venues.front().market_data_ingress_capacity = 16U;
            cfg.validated.venues.front().order_entry_ingress_capacity = 16U;

            const VenueRiskLimit v2_limit{VenueId{2U}, true, Quantity{1'000U}};
            cfg.validated.core.risk.venues.push_back(v2_limit);
            auto v2 = cfg.validated.venues.front();
            v2.id = VenueId{2U};
            v2.name = "VENUE_2";
            v2.risk = v2_limit;
            v2.market_data_channel_id = ChannelId{2U};
            v2.market_data_session_identity = "MD-SESSION-2";
            v2.order_entry_session_identity = "OE-SESSION-2";
            v2.target_comp_id = "MOCKX2";
            cfg.validated.venues.push_back(v2);

            auto r2 = cfg.validated.routes.front();
            r2.venue = VenueId{2U};
            r2.venue_name = "VENUE_2";
            r2.wire_symbol = "ALPHA_2_LONG_WIRE_SYMBOL_BEYOND_SSO";
            r2.aggressive_priority = 2U;
            r2.passive_priority = 2U;
            cfg.validated.routes.front().wire_symbol = "ALPHA_1_LONG_WIRE_SYMBOL_BEYOND_SSO";
            cfg.validated.routes.push_back(r2);

            cfg.validated.route_critical_hash =
                config::compute_route_critical_hash(cfg.validated);
            cfg.validated.route_critical_hash_hex =
                config::sha256_hex(cfg.validated.route_critical_hash);
            return cfg;
        };

        // Compact 160-slot RingFRAM: 32 cancel + 32 reconciliation reserved -> 96 normal slots.
        class NormalSaturableFramLog final : public recorder::ICommitLog {
        public:
            explicit NormalSaturableFramLog(std::span<std::byte> storage, const bool existing)
                : inner_(storage, 32U, 32U, existing) {}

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

        constexpr std::size_t kSlots = 160U;
        std::vector<std::byte> fram_buf(kSlots * recorder::kRingFramSlotBytes);
        auto open_raw_log = [&](const bool existing) {
            return std::make_unique<recorder::RingFramCommitLog>(
                fram_buf, 32U, 32U, existing);
        };

        auto make_book_view = [](const std::uint32_t venue_num,
                                 const std::uint64_t seq,
                                 const std::int64_t ask_px,
                                 const std::size_t levels = 1U) {
            md::BookView book;
            book.venue = VenueId{venue_num};
            book.channel = ChannelId{venue_num};
            book.profile = ProfileId{1U};
            book.instrument = InstrumentId{7U};
            book.feed_session_epoch = 1U;
            book.recovery_generation = 1U;
            book.view_generation = seq;
            book.last_applied_sequence = 100U + seq;
            book.next_sequence = 101U + seq;
            book.exchange_timestamp_ns = static_cast<std::int64_t>(1'000U + seq);
            book.local_receive_time_ns = 2'000U + seq;
            book.local_publication_time_ns = 2'001U + seq;
            book.feed_state = MarketDataState::Live;
            book.trading_state = InstrumentState::Trading;
            for (std::size_t lvl = 0U; lvl < levels; ++lvl) {
                assert(book.push_bid(md::Level{
                    Price{ask_px - 2 - static_cast<std::int64_t>(lvl)}, Quantity{50U}, 1U}));
                assert(book.push_ask(md::Level{
                    Price{ask_px + static_cast<std::int64_t>(lvl)}, Quantity{50U}, 1U}));
            }
            assert(book.valid());
            return CandidateRuntimeView{
                VenueId{venue_num},
                seq,
                book,
                MarketDataState::Live,
                OrderEntryState::Ready,
                EgressState::Ready,
                InstrumentState::Trading,
                true,
                true,
                true,
            };
        };

        {
            auto log = std::make_unique<NormalSaturableFramLog>(fram_buf, false);
            auto* ring = log.get();
            SorRuntime runtime(
                make_two_venue_cfg(),
                std::make_shared<RuntimeTestWireIdentityFactory>(true),
                std::move(log));

            std::uint64_t pub_gen_1 = 1U;
            std::uint64_t pub_gen_2 = 1U;
            std::uint64_t epoch_1 = 10U;
            assert(runtime.publish(OrderEntrySessionEvent{VenueId{1U}, epoch_1, OrderEntryState::Ready}));
            assert(runtime.publish(OrderEntrySessionEvent{VenueId{2U}, 10U, OrderEntryState::Ready}));
            assert(runtime.publish(RuntimeViewPublishedEvent{
                InstrumentId{7U}, make_book_view(1U, pub_gen_1, 100)}));
            assert(runtime.publish(RuntimeViewPublishedEvent{
                InstrumentId{7U}, make_book_view(2U, pub_gen_2, 101)}));
            assert(runtime.complete_recovery());

            // Admit one acknowledged resting PassiveGTC order on Venue 1.
            const ParentOrder resting{
                ParentOrderId{1U}, InstrumentId{7U}, Side::Buy,
                Quantity{4U}, Price{97U}, RoutingIntent::PassiveGTC};
            assert(runtime.submit(resting).accepted());
            const auto resting_eff = runtime.poll_egress(VenueId{1U});
            assert(resting_eff.has_value());
            const auto& resting_new = std::get<DispatchNewEffect>(*resting_eff).intent;
            assert(runtime.publish(LocalDispatchEvent{accepted_new(resting_new)}));
            adapters::NormalizedExecutionReport ack;
            ack.venue = VenueId{1U};
            ack.session_epoch = epoch_1;
            ack.wire_order_id = resting_new.wire_order_id;
            ack.execution_id = "RESTING-ACK-38";
            ack.durable_report_key = ack.execution_id;
            ack.kind = adapters::ExecutionKind::Acknowledged;
            ack.status = adapters::NormalizedOrderStatus::Working;
            ack.cumulative_quantity = Quantity{};
            ack.leaves_quantity = Quantity{4U};
            assert(runtime.publish(ExecutionReportEvent{ack}));

            // Verify pure RingFRAM !admission_fits rejection on an oversized order (leaving held == 0
            // with only the acknowledged working resting order open), then engage full FRAM Normal-lane
            // !can_commit saturation (protected_normal_records == normal_capacity) across all 3 control events.
            const ParentOrder oversized_for_fram{
                ParentOrderId{2U}, InstrumentId{7U}, Side::Buy,
                Quantity{90U}, Price{97U}, RoutingIntent::PassiveGTC};
            const auto denied_submit = runtime.submit(oversized_for_fram);
            assert(!denied_submit.accepted() &&
                   denied_submit.error == CommandError::IngressSaturated);
            ring->saturate_normal.store(true, std::memory_order_release);

            const ParentOrder trace_probe{
                ParentOrderId{900U}, InstrumentId{7U}, Side::Buy,
                Quantity{2U}, Price{102U}, RoutingIntent::AggressiveIOC};
            const auto snap_before = runtime.inspect();
            const auto trace_before = runtime.trace(trace_probe);
            const auto hwm_before = ring->durable_high_water();

            // All 3 control-event transitions must now reject & roll back cleanly in O(1)!
            assert(!runtime.publish(RuntimeViewPublishedEvent{
                InstrumentId{7U}, make_book_view(1U, pub_gen_1 + 50U, 99, 8U)}));
            assert(!runtime.publish(OrderEntrySessionEvent{
                VenueId{1U}, epoch_1 + 10U, OrderEntryState::Degraded}));
            const auto admin_down_v2 = runtime.set_venue_admin(VenueId{2U}, AdminState::Down);
            assert(!admin_down_v2.accepted() &&
                   admin_down_v2.error == CommandError::IngressSaturated &&
                   admin_down_v2.ingress_sequence == 0U);

            assert(ring->durable_high_water() == hwm_before);
            const auto snap_after = runtime.inspect();
            const auto trace_after = runtime.trace(trace_probe);
            assert(snap_after.last_ingress_sequence == snap_before.last_ingress_sequence);
            assert(snap_after.parents.size() == snap_before.parents.size());
            assert(trace_after.decision.candidate_table_generation ==
                   trace_before.decision.candidate_table_generation);
            assert(trace_after.decision.candidate_pins ==
                   trace_before.decision.candidate_pins);
            assert(trace_after.decision.allocations ==
                   trace_before.decision.allocations);

            // Priority Cancel & Reconciliation lanes remain completely isolated and make progress
            // while FRAM Normal lane stays saturated!
            assert(runtime.cancel(resting.id).accepted());
            const auto cancel_eff = runtime.poll_egress(VenueId{1U});
            assert(cancel_eff.has_value() &&
                   std::holds_alternative<DispatchCancelEffect>(*cancel_eff));
            const auto& cancel_wire = std::get<DispatchCancelEffect>(*cancel_eff).intent;
            adapters::LocalDispatchResult cancel_ld{};
            cancel_ld.child = cancel_wire.child;
            cancel_ld.state = adapters::LocalDispatchState::AcceptedLocally;
            cancel_ld.kind = adapters::DispatchAttemptKind::Cancel;
            cancel_ld.attempt_id = cancel_wire.dispatch_attempt_id;
            cancel_ld.venue = VenueId{1U};
            cancel_ld.session_epoch = cancel_wire.session_epoch;
            cancel_ld.wire_order_id = cancel_wire.cancel_wire_order_id;
            assert(runtime.publish(LocalDispatchEvent{cancel_ld}));

            adapters::NormalizedExecutionReport canceled_rep;
            canceled_rep.venue = VenueId{1U};
            canceled_rep.session_epoch = cancel_wire.session_epoch;
            canceled_rep.wire_order_id = cancel_wire.cancel_wire_order_id;
            canceled_rep.execution_id = "RESTING-CXL-38";
            canceled_rep.durable_report_key = canceled_rep.execution_id;
            canceled_rep.kind = adapters::ExecutionKind::Canceled;
            canceled_rep.status = adapters::NormalizedOrderStatus::Canceled;
            canceled_rep.cumulative_quantity = Quantity{};
            canceled_rep.leaves_quantity = Quantity{};
            assert(runtime.publish(ExecutionReportEvent{canceled_rep}));
            // Poll once more to drop the locally-canceled unpolled normal queue items.
            assert(!runtime.poll_egress(VenueId{1U}).has_value());

            // Release FRAM Normal-lane backpressure and verify Venue 1 AdminState::Down
            // compiles FIB generation 2 with Venue 1 Down and Venue 2 still Up (not the rolled-back Venue 2 Down!).
            ring->saturate_normal.store(false, std::memory_order_release);
            const auto admin_down_v1 = runtime.set_venue_admin(VenueId{1U}, AdminState::Down);
            assert(admin_down_v1.accepted());
            assert(runtime.publish(RuntimeViewPublishedEvent{
                InstrumentId{7U}, make_book_view(1U, pub_gen_1 + 60U, 99, 1U)}));
            assert(runtime.publish(RuntimeViewPublishedEvent{
                InstrumentId{7U}, make_book_view(2U, pub_gen_2 + 60U, 101, 1U)}));
            const auto trace_v1_down = runtime.trace(trace_probe);
            assert(trace_v1_down.decision.candidate_table_generation == 2U);
            assert(trace_v1_down.decision.allocations.size() == 1U &&
                   trace_v1_down.decision.allocations.front().venue == VenueId{2U});
        }

        // Restart from the same raw RingFRAM image and verify recovered FIB generation == 2 (Venue 1 Down, Venue 2 Up).
        {
            SorRuntime recovered(
                make_two_venue_cfg(),
                std::make_shared<RuntimeTestWireIdentityFactory>(true),
                open_raw_log(true));
            assert(recovered.publish(OrderEntrySessionEvent{VenueId{2U}, 20U, OrderEntryState::Ready}));
            assert(recovered.publish(RuntimeViewPublishedEvent{
                InstrumentId{7U}, make_book_view(2U, 200U, 101, 1U)}));
            assert(recovered.complete_recovery());
            const ParentOrder trace_probe{
                ParentOrderId{901U}, InstrumentId{7U}, Side::Buy,
                Quantity{2U}, Price{102U}, RoutingIntent::AggressiveIOC};
            const auto recovered_trace = recovered.trace(trace_probe);
            assert(recovered_trace.decision.candidate_table_generation == 2U);
            assert(recovered_trace.decision.allocations.size() == 1U &&
                   recovered_trace.decision.allocations.front().venue == VenueId{2U});
        }
    }

    std::filesystem::remove(restart_path, ignored);
    std::filesystem::remove(
        restart_path.string() + ".lock", ignored);
    std::filesystem::remove(
        restart_path.string() + ".checkpoint", ignored);
    return 0;
}

