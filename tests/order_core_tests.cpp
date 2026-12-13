#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../src/embedded_forwarder.hpp"
#include <cassert>

#include "sorx/order_core.hpp"
#include "sorx/transcript.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace sorx;

RouteConfig route(const std::uint32_t venue, const std::uint32_t priority) {
    return RouteConfig{
        VenueId{venue},
        InstrumentId{7U},
        "VENUE_" + std::to_string(venue),
        "ALPHA",
        "ALPHA_" + std::to_string(venue),
        *RationalConversion::create(1U, 1U),
        *RationalConversion::create(1U, 1U),
        VenueCapabilities{true, true},
        Quantity{100U},
        priority,
        priority,
        static_cast<std::uint64_t>(priority) * 100U,
        AdminState::Up,
    };
}

std::shared_ptr<const CandidateTable> make_table(const std::size_t venue_count) {
    std::vector<RouteConfig> routes;
    for (std::size_t index = 0U; index < venue_count; ++index) {
        routes.push_back(
            route(
                static_cast<std::uint32_t>(index + 1U),
                static_cast<std::uint32_t>(index)));
    }
    RouteRib rib;
    std::vector<RouteValidationError> errors;
    assert(rib.replace_all(std::move(routes), errors));
    FibCompiler compiler;
    return compiler.compile(rib);
}

CoreConfiguration configuration(const std::size_t maximum_venues) {
    CoreConfiguration config;
    config.maximum_aggressive_venues = maximum_venues;
    config.risk.generation = 11U;
    config.algorithms.push_back({InstrumentId{7U}, RoutingAlgorithm::PricePriority});
    config.risk.instruments.push_back(InstrumentRiskLimit{
        InstrumentId{7U},
        true,
        Quantity{1'000U},
        Quantity{500U},
        Notional{1'000'000U},
        Notional{500'000U},
        Price{1U},
        Price{10'000U},
        100U,
        100U,
        Quantity{10'000U},
    });
    for (std::size_t index = 0U; index < maximum_venues; ++index) {
        config.risk.venues.push_back(VenueRiskLimit{
            VenueId{static_cast<std::uint32_t>(index + 1U)},
            true,
            Quantity{10'000U},
        });
    }
    return config;
}

md::BookView book(
    const std::uint32_t venue,
    const std::int64_t bid,
    const std::int64_t ask,
    const std::uint64_t depth) {
    md::BookView view;
    view.venue = VenueId{venue};
    view.channel = ChannelId{venue};
    view.profile = ProfileId{1U};
    view.instrument = InstrumentId{7U};
    view.feed_session_epoch = 3U;
    view.recovery_generation = 4U;
    view.view_generation = 100U + venue;
    view.last_applied_sequence = 20U;
    view.next_sequence = 21U;
    view.exchange_timestamp_ns = 100U;
    view.local_receive_time_ns = 200U;
    view.local_publication_time_ns = 201U;
    view.feed_state = MarketDataState::Live;
    view.trading_state = InstrumentState::Trading;
    assert(view.push_bid(md::Level{Price{bid}, Quantity{depth}, 1U}));
    assert(view.push_ask(md::Level{Price{ask}, Quantity{depth}, 1U}));
    assert(view.valid());
    return view;
}

CandidateRuntimeView runtime_view(md::BookView view) {
    return CandidateRuntimeView{
        view.venue,
        40U + view.venue.value(),
        std::move(view),
        MarketDataState::Live,
        OrderEntryState::Ready,
        EgressState::Ready,
        InstrumentState::Trading,
        true,
        true,
        true,
    };
}

void publish_view(
    detail::EmbeddedForwarder& core,
    std::uint64_t& sequence,
    CandidateRuntimeView view,
    const bool publish_session = true) {
    if (publish_session) {
        const VenueId venue = view.venue;
        const auto session = core.apply(CoreEvent{
            ++sequence,
            OrderEntrySessionEvent{
                venue, 1U, OrderEntryState::Ready},
        });
        assert(session.command_accepted);
    }
    const auto result = core.apply(CoreEvent{
        ++sequence,
        RuntimeViewPublishedEvent{InstrumentId{7U}, std::move(view)},
    });
    assert(result.command_accepted);
}

adapters::NormalizedExecutionReport report(
    const ChildSnapshot& child,
    const std::string& execution_id,
    const adapters::ExecutionKind kind,
    const adapters::NormalizedOrderStatus status,
    const std::uint64_t last_quantity,
    const std::uint64_t cumulative_quantity,
    const std::uint64_t leaves_quantity,
    const std::int64_t last_price = 100) {
    adapters::NormalizedExecutionReport value;
    value.venue = child.venue;
    value.session_epoch = child.session_epoch;
    value.wire_order_id = child.wire_order_id;
    value.execution_id = execution_id;
    value.durable_report_key = execution_id;
    value.kind = kind;
    value.status = status;
    if (last_quantity != 0U) {
        value.last_quantity = Quantity{last_quantity};
        value.last_price = Price{last_price};
    }
    value.cumulative_quantity = Quantity{cumulative_quantity};
    value.leaves_quantity = Quantity{leaves_quantity};
    return value;
}

void aggressive_batch_and_ambiguity_test() {
    detail::EmbeddedForwarder core(configuration(2U), make_table(2U));
    std::uint64_t sequence = 0U;
    publish_view(core, sequence, runtime_view(book(1U, 99, 100, 4U)));
    publish_view(core, sequence, runtime_view(book(2U, 98, 101, 8U)));

    const ParentOrder order{
        ParentOrderId{10U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{10U},
        Price{101U},
        RoutingIntent::AggressiveIOC,
    };
    const RouteTrace pinned = core.trace(order);
    assert(pinned.hard_risk_accepted);
    assert(pinned.decision.risk_generation == 11U);
    assert(pinned.decision.candidate_pins.size() == 2U);
    assert(pinned.decision.candidate_pins[0].adjacency_generation == 41U);
    assert(pinned.decision.candidate_pins[0].book_version.has_value());
    assert(pinned.decision.candidate_pins[1].adjacency_generation == 42U);
    assert(pinned.decision.candidate_pins[1].book_version.has_value());

    const auto submit = core.apply(
        CoreEvent{++sequence, ParentSubmitEvent{order}});
    assert(submit.command_accepted);
    assert(submit.effects.size() == 2U);
    assert(submit.records.front().kind ==
           DeterministicRecordKind::ParentSubmit);
    assert(submit.records[1].kind ==
           DeterministicRecordKind::RouteDecision);
    assert(submit.records.back().kind ==
           DeterministicRecordKind::ChildPrepared);

    auto state = core.snapshot();
    assert(state.parents.size() == 1U);
    assert(state.children.size() == 2U);
    assert(state.parents.front().explicit_remainder == Quantity{});
    assert(state.children[0].risk_reservation == state.children[0].ordered);
    assert(state.children[1].risk_reservation == state.children[1].ordered);

    const auto duplicate = core.apply(
        CoreEvent{++sequence, ParentSubmitEvent{order}});
    assert(duplicate.command_accepted);
    assert(duplicate.idempotent_replay);
    assert(duplicate.effects.empty());
    assert(core.snapshot().children.size() == 2U);

    const ChildSnapshot first = core.snapshot().children.front();
    const auto& first_intent =
        std::get<DispatchNewEffect>(submit.effects.front()).intent;
    const auto started = core.apply(CoreEvent{
        ++sequence,
        DispatchStartedEvent{
            first.id,
            adapters::DispatchAttemptKind::New,
            1U,
            first_intent.venue,
            first_intent.session_epoch,
            first_intent.wire_order_id,
        },
    });
    assert(started.command_accepted);

    adapters::LocalDispatchResult dispatch_result;
    dispatch_result.child = first.id;
    dispatch_result.state =
        adapters::LocalDispatchState::AcceptedLocally;
    dispatch_result.kind = adapters::DispatchAttemptKind::New;
    dispatch_result.attempt_id = 1U;
    dispatch_result.venue = first_intent.venue;
    dispatch_result.session_epoch = first_intent.session_epoch;
    dispatch_result.wire_order_id = first_intent.wire_order_id;
    const auto accepted = core.apply(CoreEvent{
        ++sequence,
        LocalDispatchEvent{std::move(dispatch_result)},
    });
    assert(accepted.command_accepted);
    assert(core.snapshot().children.front().state ==
           ChildState::PendingAcknowledgement);

    const auto timeout = core.apply(CoreEvent{
        ++sequence,
        DispatchTimeoutEvent{first.id, "FIX response timeout"},
    });
    assert(!timeout.reports.empty());
    state = core.snapshot();
    assert(state.children.front().state == ChildState::Ambiguous);
    assert(state.children.front().risk_reservation == first.ordered);
    assert(state.parents.front().state == ParentState::Suspended);
}

void execution_capacity_suspension_is_durable() {
    auto config = configuration(1U);
    config.capacities.executions = 8;
    detail::EmbeddedForwarder core(config, make_table(1U));
    std::uint64_t sequence{};
    publish_view(core, sequence, runtime_view(book(1U, 99, 100, 10U)));

    // 10-lot child needs 10 + 2 = 12 keys > 8: refused cleanly before egress.
    const ParentOrder oversized{ParentOrderId{29}, InstrumentId{7}, Side::Buy,
                                Quantity{10}, Price{100}, RoutingIntent::AggressiveIOC};
    const auto refused = core.apply({++sequence, ParentSubmitEvent{oversized}});
    assert(!refused.command_accepted && refused.command_error == CommandError::IngressSaturated);
    assert(core.snapshot().children.empty());
    assert(core.snapshot().execution_capacity_refusals == 1U);

    // 5-lot child needs 5 + 2 = 7 keys <= 8: admitted, survives repeat Working statuses,
    // persists reservations across save/restore, and settles to zero risk.
    const ParentOrder admitted{ParentOrderId{30}, InstrumentId{7}, Side::Buy,
                               Quantity{5}, Price{100}, RoutingIntent::AggressiveIOC};
    assert(core.apply({++sequence, ParentSubmitEvent{admitted}}).command_accepted);
    assert(core.snapshot().execution_dedup_reserved == 7U);

    const ParentOrder second{ParentOrderId{31}, InstrumentId{7}, Side::Buy,
                             Quantity{2}, Price{100}, RoutingIntent::AggressiveIOC};
    assert(!core.apply({++sequence, ParentSubmitEvent{second}}).command_accepted);
    assert(core.snapshot().execution_capacity_refusals == 2U);

    const auto child = core.snapshot().children.front();
    for (int i = 0; i < 4; ++i) {
        auto ack = report(child, "ACK-" + std::to_string(i), adapters::ExecutionKind::Acknowledged,
                          adapters::NormalizedOrderStatus::Working, 0, 0, 5);
        assert(core.apply({++sequence, ExecutionReportEvent{ack}}).command_accepted);
    }
    auto partial = report(child, "TRADE-1", adapters::ExecutionKind::Trade,
                          adapters::NormalizedOrderStatus::PartiallyFilled, 2, 2, 3);
    assert(core.apply({++sequence, ExecutionReportEvent{partial}}).command_accepted);

    detail::EmbeddedForwarder restored(config, make_table(1U));
    restored.restore_state(core.save_state());
    auto state = restored.snapshot();
    sequence = state.last_ingress_sequence;
    assert(state.execution_dedup_capacity == 8U);
    assert(state.execution_dedup_reserved == 4U);  // 3 remaining fill + 1 terminal
    assert(state.children.front().risk_reservation == Quantity{3});

    auto final_fill = report(child, "TRADE-2", adapters::ExecutionKind::Trade,
                             adapters::NormalizedOrderStatus::Filled, 3, 5, 0);
    assert(restored.apply({++sequence, ExecutionReportEvent{final_fill}}).command_accepted);
    state = restored.snapshot();
    assert(state.children.front().state == ChildState::Filled);
    assert(state.children.front().risk_reservation == Quantity{});
    assert(state.execution_dedup_reserved == 0U);
}

void reordered_and_duplicate_execution_test() {
    detail::EmbeddedForwarder core(configuration(1U), make_table(1U));
    std::uint64_t sequence = 0U;
    publish_view(core, sequence, runtime_view(book(1U, 99, 100, 10U)));
    const ParentOrder order{
        ParentOrderId{20U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{10U},
        Price{100U},
        RoutingIntent::AggressiveIOC,
    };
    assert(core.apply(CoreEvent{++sequence, ParentSubmitEvent{order}})
               .command_accepted);
    const ChildSnapshot child = core.snapshot().children.front();

    const auto second_fill = report(
        child,
        "EXEC-2",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::Filled,
        5U,
        10U,
        0U);
    auto oversized = second_fill;
    oversized.reject_reason.assign(configuration(1U).capacities.audit_payload_bytes, 'x');
    const auto rejected = core.apply_borrowed(CoreEvent{sequence + 1U, ExecutionReportEvent{oversized}});
    assert(!rejected.command_accepted && rejected.command_error == CommandError::IngressSaturated);
    assert(rejected.records.empty() && rejected.reports.empty());
    assert(core.snapshot().children.front().risk_reservation == Quantity{10U});
    assert(core.apply(
                   CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{second_fill},
                   })
               .command_accepted);
    // CumQty=10 arrived before the missing CumQty=5 report. The core retains
    // it without advancing accounting until the monotonic predecessor arrives.
    assert(core.snapshot().children.front().filled == Quantity{});

    const auto first_fill = report(
        child,
        "EXEC-1",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::PartiallyFilled,
        5U,
        5U,
        5U);
    assert(core.apply(
                   CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{first_fill},
                   })
               .command_accepted);
    auto state = core.snapshot();
    assert(state.children.front().filled == Quantity{10U});
    assert(state.children.front().state == ChildState::Filled);
    assert(state.children.front().risk_reservation == Quantity{});
    assert(state.parents.front().cumulative_filled == Quantity{10U});
    assert(state.parents.front().state == ParentState::Filled);

    assert(core.apply(
                   CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{second_fill},
                   })
               .command_accepted);
    state = core.snapshot();
    assert(state.parents.front().cumulative_filled == Quantity{10U});
}

void execution_id_reuse_across_sessions_test() {
    detail::EmbeddedForwarder core(configuration(1U), make_table(1U));
    std::uint64_t sequence = 0;
    constexpr VenueId venue{1};
    publish_view(core, sequence, runtime_view(book(1, 99, 100, 4)), false);
    for (const std::uint64_t epoch : {1U, 2U}) {
        assert(core.apply(CoreEvent{++sequence, OrderEntrySessionEvent{
            venue, epoch, OrderEntryState::Ready}}).command_accepted);
        const ParentOrder order{ParentOrderId{30 + epoch}, InstrumentId{7}, Side::Buy,
                                Quantity{4}, Price{100}, RoutingIntent::AggressiveIOC};
        const auto submission = core.apply(CoreEvent{++sequence, ParentSubmitEvent{order}});
        assert(submission.command_accepted && submission.effects.size() == 1);
        const auto snapshot = core.snapshot();
        const auto child = std::find_if(snapshot.children.begin(), snapshot.children.end(),
            [&](const ChildSnapshot& item) { return item.parent == order.id; });
        assert(child != snapshot.children.end() && child->venue == venue && child->session_epoch == epoch);

        const auto check_accounting = [&](Quantity filled, Quantity outstanding) {
            const auto state = core.snapshot();
            const auto current = std::find_if(state.children.begin(), state.children.end(),
                [&](const ChildSnapshot& item) { return item.id == child->id; });
            const auto parent = std::find_if(state.parents.begin(), state.parents.end(),
                [&](const ParentSnapshot& item) { return item.order.id == order.id; });
            assert(current != state.children.end() && parent != state.parents.end());
            assert(current->filled == filled && parent->cumulative_filled == filled);
            assert(current->risk_reservation == outstanding);
            assert(filled.units + outstanding.units == current->ordered.units);
        };
        check_accounting(Quantity{}, Quantity{4});
        // A live child in each FIX session receives the same ExecID, then a retransmission.
        const auto fill = report(*child, "SESSION-FILL", adapters::ExecutionKind::Trade,
            adapters::NormalizedOrderStatus::PartiallyFilled, 1, 1, 3);
        assert(core.apply(CoreEvent{++sequence, ExecutionReportEvent{fill}}).command_accepted);
        check_accounting(Quantity{1}, Quantity{3});
        const auto duplicate = core.apply(CoreEvent{++sequence, ExecutionReportEvent{fill}});
        assert(duplicate.command_accepted && duplicate.reports.empty());
        assert(std::none_of(duplicate.records.begin(), duplicate.records.end(), [](const auto& record) {
            return record.kind == DeterministicRecordKind::ExecutionCanonicalized ||
                   record.kind == DeterministicRecordKind::RiskReservationReleased;
        }));
        check_accounting(Quantity{1}, Quantity{3});

        const auto finish = report(*child, "SESSION-CLOSE", adapters::ExecutionKind::Trade,
            adapters::NormalizedOrderStatus::Filled, 3, 4, 0);
        assert(core.apply(CoreEvent{++sequence, ExecutionReportEvent{finish}}).command_accepted);
        check_accounting(Quantity{4}, Quantity{});
        assert(core.apply(CoreEvent{++sequence, OrderEntrySessionEvent{
            venue, epoch, OrderEntryState::Disconnected}}).command_accepted);
    }
}

void cancel_ignores_feed_and_replace_race_test() {
    detail::EmbeddedForwarder core(configuration(1U), make_table(1U));
    std::uint64_t sequence = 0U;
    publish_view(core, sequence, runtime_view(book(1U, 99, 100, 20U)));
    const ParentOrder order{
        ParentOrderId{30U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{10U},
        Price{99U},
        RoutingIntent::PassiveGTC,
    };
    const auto submit =
        core.apply(CoreEvent{++sequence, ParentSubmitEvent{order}});
    assert(submit.command_accepted);
    assert(submit.effects.size() == 1U);
    const ChildSnapshot old_child = core.snapshot().children.front();

    auto failed_feed = runtime_view(book(1U, 99, 100, 20U));
    failed_feed.market_data_state = MarketDataState::Failed;
    failed_feed.feed_sufficiently_fresh = false;
    ++failed_feed.adjacency_generation;
    failed_feed.book->feed_state = MarketDataState::Failed;
    ++failed_feed.book->view_generation;
    publish_view(core, sequence, std::move(failed_feed), false);

    const auto initial_fill = report(
        old_child,
        "FILL-1",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::PartiallyFilled,
        2U,
        2U,
        8U,
        99);
    assert(core.apply(
                   CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{initial_fill},
                   })
               .command_accepted);

    const auto replace_result = core.apply(CoreEvent{
        ++sequence,
        ParentReplaceEvent{
            ParentReplace{order.id, Quantity{8U}, Price{98U}}},
    });
    assert(replace_result.command_accepted);
    assert(replace_result.effects.size() == 1U);
    assert(std::holds_alternative<DispatchCancelEffect>(
        replace_result.effects.front()));

    const auto racing_fill = report(
        old_child,
        "FILL-2",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::PartiallyFilled,
        4U,
        6U,
        4U,
        99);
    assert(core.apply(
                   CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{racing_fill},
                   })
               .command_accepted);

    const auto terminal_cancel = report(
        old_child,
        "CANCEL-1",
        adapters::ExecutionKind::Canceled,
        adapters::NormalizedOrderStatus::Canceled,
        0U,
        6U,
        4U);
    const auto canceled = core.apply(
        CoreEvent{
            ++sequence,
            ExecutionReportEvent{terminal_cancel},
        });
    assert(canceled.command_accepted);

    const auto state = core.snapshot();
    assert(state.parents.front().cumulative_filled == Quantity{6U});
    assert(state.parents.front().revision == 2U);
    assert(state.parents.front().order.quantity == Quantity{2U});
    assert(state.children.size() == 1U);
    assert(state.parents.front().state == ParentState::Rejected);
    assert(state.parents.front().explicit_remainder == Quantity{2U});
}

void cancel_without_fib_lookup_test() {
    detail::EmbeddedForwarder core(configuration(1U), make_table(1U));
    std::uint64_t sequence = 0U;
    publish_view(core, sequence, runtime_view(book(1U, 99, 100, 20U)));
    const ParentOrder order{
        ParentOrderId{40U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{5U},
        Price{99U},
        RoutingIntent::PassiveGTC,
    };
    const auto submitted =
        core.apply(CoreEvent{++sequence, ParentSubmitEvent{order}});
    assert(submitted.command_accepted);
    assert(submitted.effects.size() == 1U);
    const auto& intent =
        std::get<DispatchNewEffect>(submitted.effects.front()).intent;
    assert(core.apply(CoreEvent{
                    ++sequence,
                    DispatchStartedEvent{
                        intent.child,
                        adapters::DispatchAttemptKind::New,
                        1U,
                        intent.venue,
                        intent.session_epoch,
                        intent.wire_order_id,
                    }})
               .command_accepted);
    adapters::LocalDispatchResult accepted;
    accepted.child = intent.child;
    accepted.state = adapters::LocalDispatchState::AcceptedLocally;
    accepted.kind = adapters::DispatchAttemptKind::New;
    accepted.attempt_id = 1U;
    accepted.venue = intent.venue;
    accepted.session_epoch = intent.session_epoch;
    accepted.wire_order_id = intent.wire_order_id;
    assert(core.apply(CoreEvent{
                    ++sequence,
                    LocalDispatchEvent{std::move(accepted)}})
               .command_accepted);

    auto withdrawn = runtime_view(book(1U, 99, 100, 20U));
    withdrawn.market_data_state = MarketDataState::Failed;
    withdrawn.order_entry_state = OrderEntryState::Degraded;
    withdrawn.feed_sufficiently_fresh = false;
    ++withdrawn.adjacency_generation;
    withdrawn.book->feed_state = MarketDataState::Failed;
    ++withdrawn.book->view_generation;
    publish_view(core, sequence, std::move(withdrawn), false);

    const auto cancel =
        core.apply(CoreEvent{++sequence, ParentCancelEvent{order.id}});
    assert(cancel.command_accepted);
    assert(cancel.effects.size() == 1U);
    assert(std::holds_alternative<DispatchCancelEffect>(
        cancel.effects.front()));
}

void deterministic_observation_time_and_monotonic_guard_test() {
    detail::EmbeddedForwarder core(configuration(1U), make_table(1U));
    std::uint64_t sequence = 0U;

    auto finite_view = runtime_view(book(1U, 99, 100, 20U));
    finite_view.maximum_quote_age_ns = 1'000U;  // receive_time_ns = 200U

    // Unstamped setup events keep last_observation_time_ns == 0U; submitting an
    // order against a finite-quote-age slot without an observation timestamp
    // must fail closed rather than fabricating age 0.
    assert(core.apply(CoreEvent{
                    ++sequence,
                    OrderEntrySessionEvent{
                        VenueId{1U}, 1U, OrderEntryState::Ready}})
               .command_accepted);
    assert(core.apply(CoreEvent{
                    ++sequence,
                    RuntimeViewPublishedEvent{InstrumentId{7U}, finite_view}})
               .command_accepted);
    assert(core.last_observation_time_ns() == 0U);
    assert(!core.recovery_consistent());

    const ParentOrder probe{
        ParentOrderId{50U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{2U},
        Price{100U},
        RoutingIntent::AggressiveIOC,
    };
    assert(!core.trace(probe).decision.accepted());
    const auto unstamped_submit =
        core.apply_borrowed(CoreEvent{sequence + 1U, ParentSubmitEvent{probe}, 0U});
    assert(!unstamped_submit.command_accepted);
    assert(unstamped_submit.command_error == CommandError::InvalidCommand);
    assert(unstamped_submit.rejected_before_mutation);
    assert(core.snapshot().last_ingress_sequence == sequence);

    // Explicit observation_time_ns within [201, 1200] succeeds; equal timestamp
    // on the next event is accepted.
    const auto stamped_submit =
        core.apply(CoreEvent{++sequence, ParentSubmitEvent{probe}, 500U});
    assert(stamped_submit.command_accepted);
    assert(stamped_submit.effects.size() == 1U);
    assert(core.last_observation_time_ns() == 500U);

    const ParentOrder second{
        ParentOrderId{51U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{2U},
        Price{100U},
        RoutingIntent::AggressiveIOC,
    };
    const auto equal_ts_submit =
        core.apply(CoreEvent{++sequence, ParentSubmitEvent{second}, 500U});
    assert(equal_ts_submit.command_accepted);
    assert(equal_ts_submit.effects.size() == 1U);

    // Backwards timestamp (< 500U) and dropping back to 0U are rejected before mutation.
    for (const std::uint64_t invalid_ts : {std::uint64_t{499U}, std::uint64_t{0U}}) {
        const ParentOrder bad_order{
            ParentOrderId{52U},
            InstrumentId{7U},
            Side::Buy,
            Quantity{1U},
            Price{100U},
            RoutingIntent::AggressiveIOC,
        };
        const auto rejected_tx = core.apply_borrowed(
            CoreEvent{sequence + 1U, ParentSubmitEvent{bad_order}, invalid_ts});
        assert(!rejected_tx.command_accepted);
        assert(rejected_tx.command_error == CommandError::InvalidCommand);
        assert(rejected_tx.rejected_before_mutation);
        assert(core.last_observation_time_ns() == 500U);
        assert(core.snapshot().last_ingress_sequence == sequence);
    }

    // Snapshot inspection uses recorded last_observation_time_ns (500U) by
    // default, and honors explicit observed_at_ns boundaries (1200U fresh vs 1201U stale).
    const ParentOrder trace_probe{
        ParentOrderId{53U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{1U},
        Price{100U},
        RoutingIntent::AggressiveIOC,
    };
    assert(core.trace(trace_probe).decision.accepted());
    assert(core.trace(trace_probe, 1'200U).decision.accepted());
    const auto stale_trace = core.trace(trace_probe, 1'201U);
    assert(!stale_trace.decision.accepted());
    assert(!stale_trace.decision.exclusions.empty());
    assert(stale_trace.decision.exclusions.front().reason ==
           CandidateExclusionReason::StaleBook);

    // Checkpoint save/restore preserves last_observation_time_ns; begin_recovery()
    // resets it for a new post-reboot monotonic clock epoch.
    const auto saved = core.save_state();
    detail::EmbeddedForwarder restored(configuration(1U), make_table(1U));
    restored.restore_state(saved);
    assert(restored.last_observation_time_ns() == 500U);
    restored.begin_recovery();
    assert(restored.last_observation_time_ns() == 0U);
    assert(restored
               .apply(CoreEvent{
                   ++sequence,
                   OrderEntrySessionEvent{
                       VenueId{1U}, 2U, OrderEntryState::Ready},
                   50U})
               .command_accepted);
    assert(restored.last_observation_time_ns() == 50U);
}

void execution_probe_slack_and_incremental_rollback_test() {
    auto cfg = configuration(1U);
    cfg.capacities.parents = 2U;
    cfg.capacities.completed_parents = 16U;
    cfg.capacities.archived_children = 16U;
    cfg.capacities.executions = 16U;

    detail::EmbeddedForwarder core(cfg, make_table(1U));
    const auto& rk = core.route_kernel();
    assert(rk.execution_table_slot_capacity() == 32U);
    assert(core.snapshot().execution_dedup_capacity == 16U);

    std::uint64_t sequence = 0U;
    publish_view(core, sequence, runtime_view(book(1U, 99, 100, 100U)));

    // 1. Verify O(delta) rollback parity across submit, cancel-wire planning,
    // out-of-order execution report, and slot-recycling archive_for_reuse.
    {
        const auto before_submit = core.save_state();
        core.begin_transition();
        const auto tx = core.apply_borrowed(CoreEvent{
            ++sequence,
            ParentSubmitEvent{ParentOrder{
                ParentOrderId{800U}, InstrumentId{7U}, Side::Buy,
                Quantity{2U}, Price{98U}, RoutingIntent::PassiveGTC}},
            300U});
        assert(tx.command_accepted);
        assert(!rk.dirty_parent_slots().empty());
        core.rollback_forwarding_transition();
        --sequence;
        assert(core.save_state() == before_submit);
    }

    // Commit a working 2-lot GTC order (reserves 2 + 2 = 4 of 16 logical execution keys).
    core.begin_transition();
    assert(core
               .apply(CoreEvent{
                   ++sequence,
                   ParentSubmitEvent{ParentOrder{
                       ParentOrderId{801U}, InstrumentId{7U}, Side::Buy,
                       Quantity{2U}, Price{98U}, RoutingIntent::PassiveGTC}},
                   301U})
               .command_accepted);
    core.commit_transition();
    const auto gtc_child = core.snapshot().children.front();
    assert(core
               .apply(CoreEvent{
                   ++sequence,
                   DispatchStartedEvent{
                       gtc_child.id, adapters::DispatchAttemptKind::New, 0U,
                       gtc_child.venue, gtc_child.session_epoch, gtc_child.wire_order_id},
                   302U})
               .command_accepted);
    adapters::LocalDispatchResult local_ok{};
    local_ok.child = gtc_child.id;
    local_ok.state = adapters::LocalDispatchState::AcceptedLocally;
    local_ok.kind = adapters::DispatchAttemptKind::New;
    local_ok.attempt_id = core.snapshot().last_dispatch_attempt_id;
    local_ok.venue = gtc_child.venue;
    local_ok.session_epoch = gtc_child.session_epoch;
    local_ok.wire_order_id = gtc_child.wire_order_id;
    assert(core.apply(CoreEvent{++sequence, LocalDispatchEvent{local_ok}, 303U}).command_accepted);
    assert(core
               .apply(CoreEvent{
                   ++sequence,
                   ExecutionReportEvent{report(
                       gtc_child, "ACK-801", adapters::ExecutionKind::Acknowledged,
                       adapters::NormalizedOrderStatus::Working, 0U, 0U, 2U)},
                   304U})
               .command_accepted);

    // Roll back a ParentCancelEvent (which allocates cancel_wire & inserts into identities),
    // then verify a fresh ParentCancelEvent succeeds without duplicate wire collision!
    {
        const auto before_cancel = core.save_state();
        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       ++sequence,
                       ParentCancelEvent{ParentOrderId{801U}},
                       305U})
                   .command_accepted);
        core.rollback_forwarding_transition();
        --sequence;
        assert(core.save_state() == before_cancel);
    }

    // Roll back a partial fill execution report (which inserts into executions &occupancy bitset),
    // then apply out-of-order terminal fill followed by partial fill to exercise bitset drain!
    {
        const auto before_fill = core.save_state();
        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{report(
                           gtc_child, "FILL-801-1", adapters::ExecutionKind::Trade,
                           adapters::NormalizedOrderStatus::PartiallyFilled, 1U, 1U, 1U, 98)},
                       305U})
                   .command_accepted);
        assert(!rk.dirty_execution_slots().empty());
        core.rollback_forwarding_transition();
        --sequence;
        assert(core.save_state() == before_fill);
    }

    // Out-of-order terminal fill arrives first (stored as pending in 2x execution table),
    // then partial fill arrives and drains the pending terminal via execution_occupancy_bits!
    assert(core
               .apply(CoreEvent{
                   ++sequence,
                   ExecutionReportEvent{report(
                       gtc_child, "FILL-801-2", adapters::ExecutionKind::Trade,
                       adapters::NormalizedOrderStatus::Filled, 1U, 2U, 0U, 98)},
                   305U})
               .command_accepted);
    assert(core.snapshot().parents.front().state == ParentState::Suspended);
    assert(core
               .apply(CoreEvent{
                   ++sequence,
                   ExecutionReportEvent{report(
                       gtc_child, "FILL-801-1", adapters::ExecutionKind::Trade,
                       adapters::NormalizedOrderStatus::PartiallyFilled, 1U, 1U, 1U, 98)},
                   306U})
               .command_accepted);
    assert(core.snapshot().parents.front().state == ParentState::Filled);
    assert(core.snapshot().execution_dedup_occupied == 3U);

    // Fill remaining logical execution keys up to 11/16 across 4 more completed orders
    // (wrapping the 2-slot parent table to test archive_for_reuse rollback parity too!).
    std::uint64_t obs_ns = 400U;
    for (std::uint64_t ord_num = 802U; ord_num <= 805U; ++ord_num) {
        if (ord_num == 804U) {
            // Both parent slots are now Occupied by completed orders; test rolling back
            // a slot-recycling submit that triggers archive_for_reuse!
            const auto before_recycle = core.save_state();
            core.begin_transition();
            assert(core
                       .apply_borrowed(CoreEvent{
                           ++sequence,
                           ParentSubmitEvent{ParentOrder{
                               ParentOrderId{ord_num}, InstrumentId{7U}, Side::Buy,
                               Quantity{1U}, Price{100U}, RoutingIntent::AggressiveIOC}},
                           ++obs_ns})
                       .command_accepted);
            assert(rk.completed_parent_count() > rk.transition_completed_base());
            assert(rk.archived_child_count() > rk.transition_archived_base());
            core.rollback_forwarding_transition();
            --sequence;
            --obs_ns;
            assert(core.save_state() == before_recycle);
        }

        assert(core
                   .apply(CoreEvent{
                       ++sequence,
                       ParentSubmitEvent{ParentOrder{
                           ParentOrderId{ord_num}, InstrumentId{7U}, Side::Buy,
                           Quantity{1U}, Price{100U}, RoutingIntent::AggressiveIOC}},
                       ++obs_ns})
                   .command_accepted);
        ChildSnapshot c_snap;
        for (const auto& ch : core.snapshot().children) {
            if (ch.parent == ParentOrderId{ord_num}) c_snap = ch;
        }
        assert(core
                   .apply(CoreEvent{
                       ++sequence,
                       DispatchStartedEvent{
                           c_snap.id, adapters::DispatchAttemptKind::New, 0U,
                           c_snap.venue, c_snap.session_epoch, c_snap.wire_order_id},
                       ++obs_ns})
                   .command_accepted);
        adapters::LocalDispatchResult ld{};
        ld.child = c_snap.id;
        ld.state = adapters::LocalDispatchState::AcceptedLocally;
        ld.kind = adapters::DispatchAttemptKind::New;
        ld.attempt_id = core.snapshot().last_dispatch_attempt_id;
        ld.venue = c_snap.venue;
        ld.session_epoch = c_snap.session_epoch;
        ld.wire_order_id = c_snap.wire_order_id;
        assert(core.apply(CoreEvent{++sequence, LocalDispatchEvent{ld}, ++obs_ns}).command_accepted);
        assert(core
                   .apply(CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{report(
                           c_snap, "ACK-" + std::to_string(ord_num),
                           adapters::ExecutionKind::Acknowledged,
                           adapters::NormalizedOrderStatus::Working, 0U, 0U, 1U)},
                       ++obs_ns})
                   .command_accepted);
        assert(core
                   .apply(CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{report(
                           c_snap, "FILL-" + std::to_string(ord_num),
                           adapters::ExecutionKind::Trade,
                           adapters::NormalizedOrderStatus::Filled, 1U, 1U, 0U, 100)},
                       ++obs_ns})
                   .command_accepted);
        // Duplicate ExecID replay must be accepted as a duplicate no-op without consuming another logical slot.
        assert(core
                   .apply(CoreEvent{
                       ++sequence,
                       ExecutionReportEvent{report(
                           c_snap, "FILL-" + std::to_string(ord_num),
                           adapters::ExecutionKind::Trade,
                           adapters::NormalizedOrderStatus::Filled, 1U, 1U, 0U, 100)},
                       ++obs_ns})
                   .command_accepted);
    }

    // 3 + 4 * 2 = 11 occupied keys out of 16 logical capacity (load factor 11/32 = 0.34 < 0.50).
    // A 4-lot child needs 4 + 2 = 6 keys > 5 unreserved logical keys -> refused cleanly!
    const auto snap_before_refusal = core.snapshot();
    assert(snap_before_refusal.execution_dedup_capacity == 16U);
    assert(snap_before_refusal.execution_dedup_occupied == 11U);
    assert(snap_before_refusal.execution_dedup_reserved == 0U);

    const auto refused = core.apply(CoreEvent{
        ++sequence,
        ParentSubmitEvent{ParentOrder{
            ParentOrderId{899U}, InstrumentId{7U}, Side::Buy,
            Quantity{4U}, Price{100U}, RoutingIntent::AggressiveIOC}},
        ++obs_ns});
    assert(!refused.command_accepted);
    assert(refused.command_error == CommandError::IngressSaturated);
    assert(core.snapshot().execution_capacity_refusals == 1U);

    // A 3-lot child needs 3 + 2 = 5 keys == 5 unreserved logical keys -> accepted (100% logical reservation, <= 0.50 table load)!
    assert(core
               .apply(CoreEvent{
                   ++sequence,
                   ParentSubmitEvent{ParentOrder{
                       ParentOrderId{900U}, InstrumentId{7U}, Side::Buy,
                       Quantity{3U}, Price{100U}, RoutingIntent::AggressiveIOC}},
                   ++obs_ns})
               .command_accepted);
    const auto full_logical_snap = core.snapshot();
    assert(full_logical_snap.execution_dedup_occupied + full_logical_snap.execution_dedup_reserved == 16U);
    assert(rk.execution_table_slot_capacity() == 32U);
}

void control_event_rollback_and_fib_standby_test() {
    // 1. Verify FibCompiler standby pool reuse, immutable retained snapshots,
    // and rollback_to cache coherency when a different venue updates next.
    RouteRib rib;
    std::vector<RouteValidationError> errors;
    RouteConfig r1 = route(1U, 0U);
    RouteConfig r2 = route(2U, 1U);
    r1.wire_symbol = "LONG-WIRE-SYMBOL-BEYOND-SSO-CAPACITY-VENUE-1";
    r2.wire_symbol = "LONG-WIRE-SYMBOL-BEYOND-SSO-CAPACITY-VENUE-2";
    assert(rib.replace_all({r1, r2}, errors));
    assert(rib.revision() == 1U);

    FibCompiler compiler;
    auto fib_v1 = compiler.compile(rib);
    compiler.reserve_standby(rib);
    assert(fib_v1->generation() == 1U);
    assert(fib_v1->source_rib_revision() == 1U);

    assert(rib.set_admin(VenueId{2U}, AdminState::Down));
    assert(rib.revision() == 2U);
    auto fib_speculative = compiler.compile(rib);
    assert(fib_speculative->generation() == 2U);
    assert(fib_speculative.get() != fib_v1.get());
    assert(fib_v1->find(InstrumentId{7U})->candidates[1].admin_state == AdminState::Up);
    assert(fib_speculative->find(InstrumentId{7U})->candidates[1].admin_state == AdminState::Down);

    // Simulate coordinator rollback of venue 2 Down, then set venue 1 Down (reusing revision 2).
    assert(rib.set_admin(VenueId{2U}, AdminState::Up));
    assert(rib.restore_revision(1U));
    compiler.rollback_to(fib_v1);
    fib_speculative.reset();

    assert(rib.set_admin(VenueId{1U}, AdminState::Down));
    assert(rib.revision() == 2U);
    const auto fib_v2 = compiler.compile(rib);
    assert(fib_v2->generation() == 2U);
    assert(fib_v2->source_rib_revision() == 2U);
    assert(fib_v2->find(InstrumentId{7U})->candidates[0].admin_state == AdminState::Down);
    assert(fib_v2->find(InstrumentId{7U})->candidates[1].admin_state == AdminState::Up);

    // Verify CoreEventTranscriptCodec::encode_into byte-for-byte parity with encode().
    {
        const std::vector<CoreEvent> sample_events{
            CoreEvent{1U, OrderEntrySessionEvent{VenueId{1U}, 77U, OrderEntryState::Ready}, 100U},
            CoreEvent{2U, RuntimeViewPublishedEvent{InstrumentId{7U}, runtime_view(book(1U, 99, 100, 50U))}, 101U},
            CoreEvent{3U, CandidateTablePublishedEvent{fib_v2}, 102U},
        };
        std::vector<std::byte> into_buf;
        into_buf.reserve(4096U);
        CoreEventTranscriptCodec::encode_into(sample_events, into_buf);
        const auto direct_buf = CoreEventTranscriptCodec::encode(sample_events);
        assert(into_buf == direct_buf);
    }

    // 2. Verify EmbeddedForwarder::rollback_transition() bit-exact save_state()
    // restoration across initial slot append, view update, session_intervened,
    // speculative save_active_head_into() cache refresh, and FIB publication.
    detail::EmbeddedForwarder core(configuration(2U), fib_v1);
    std::vector<std::byte> head_scratch;
    head_scratch.reserve(core.maximum_active_head_size());

    // 2a. Initial empty control state rollback (session + first view slot append).
    {
        const auto before_empty = core.save_state();
        core.begin_transition();
        core.set_egress_credits(VenueId{1U}, 12U, 8U);
        assert(core
                   .apply_borrowed(CoreEvent{
                       1U,
                       OrderEntrySessionEvent{VenueId{1U}, 10U, OrderEntryState::Ready},
                       500U})
                   .command_accepted);
        head_scratch.clear();
        core.save_active_head_into(head_scratch);
        core.rollback_transition();
        assert(core.last_observation_time_ns() == 0U);
        assert(core.save_state() == before_empty);

        core.begin_transition();
        core.set_egress_credits(VenueId{1U}, 12U, 8U);
        assert(core
                   .apply_borrowed(CoreEvent{
                       1U,
                       RuntimeViewPublishedEvent{
                           InstrumentId{7U}, runtime_view(book(1U, 99, 100, 25U))},
                       500U})
                   .command_accepted);
        head_scratch.clear();
        core.save_active_head_into(head_scratch);
        core.rollback_transition();
        assert(core.last_observation_time_ns() == 0U);
        assert(core.save_state() == before_empty);
    }

    std::uint64_t sequence = 0U;
    std::uint64_t obs_ns = 1'000U;
    for (const std::uint32_t v : {1U, 2U}) {
        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       ++sequence,
                       OrderEntrySessionEvent{VenueId{v}, 10U, OrderEntryState::Ready},
                       ++obs_ns})
                   .command_accepted);
        core.commit_transition();

        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       ++sequence,
                       RuntimeViewPublishedEvent{
                           InstrumentId{7U},
                           runtime_view(book(v, 98, v == 1U ? 100 : 101, 40U))},
                       ++obs_ns})
                   .command_accepted);
        core.commit_transition();
    }

    const ParentOrder probe_order{
        ParentOrderId{950U}, InstrumentId{7U}, Side::Buy,
        Quantity{5U}, Price{101U}, RoutingIntent::AggressiveIOC};

    // 2b. Full-depth 32x32 RuntimeViewPublishedEvent rollback + rejected stale view rollback.
    {
        const auto before_view = core.save_state();
        const auto trace_before = core.trace(probe_order, obs_ns);

        md::BookView deep_book = book(1U, 99, 100, 10U);
        deep_book.clear_depth();
        deep_book.view_generation = 250U;
        deep_book.last_applied_sequence = 90U;
        deep_book.next_sequence = 91U;
        for (std::size_t lvl = 0U; lvl < md::kMaxDepthLevels; ++lvl) {
            assert(deep_book.push_bid(md::Level{
                Price{static_cast<std::int64_t>(98 - lvl)}, Quantity{10U}, 1U}));
            assert(deep_book.push_ask(md::Level{
                Price{static_cast<std::int64_t>(99 + lvl)}, Quantity{10U}, 1U}));
        }
        assert(deep_book.valid());
        CandidateRuntimeView deep_view = runtime_view(deep_book);
        deep_view.adjacency_generation = 99U;

        core.begin_transition();
        core.set_egress_credits(VenueId{1U}, 4U, 8U);
        assert(core
                   .apply_borrowed(CoreEvent{
                       sequence + 1U,
                       RuntimeViewPublishedEvent{InstrumentId{7U}, deep_view},
                       obs_ns + 50U})
                   .command_accepted);
        head_scratch.clear();
        core.save_active_head_into(head_scratch);
        core.rollback_transition();
        assert(core.last_observation_time_ns() == obs_ns);
        assert(core.save_state() == before_view);
        assert(core.trace(probe_order, obs_ns).decision.candidate_pins ==
               trace_before.decision.candidate_pins);

        // Stale publisher adjacency generation rejected inside publish() also rolls back cleanly.
        CandidateRuntimeView stale_view = deep_view;
        stale_view.adjacency_generation = 1U;
        core.begin_transition();
        const auto stale_res = core.apply_borrowed(CoreEvent{
            sequence + 1U,
            RuntimeViewPublishedEvent{InstrumentId{7U}, stale_view},
            obs_ns + 60U});
        assert(!stale_res.command_accepted);
        core.rollback_transition();
        assert(core.save_state() == before_view);
    }

    // 2c. OrderEntrySessionEvent rollback restores session_intervened, epoch, and slot generations.
    {
        const auto before_session = core.save_state();
        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       sequence + 1U,
                       OrderEntrySessionEvent{VenueId{1U}, 25U, OrderEntryState::Degraded},
                       obs_ns + 100U})
                   .command_accepted);
        head_scratch.clear();
        core.save_active_head_into(head_scratch);
        core.rollback_transition();
        assert(core.save_state() == before_session);

        // Because session_intervened rolled back to 0, a view update at the same
        // publisher adjacency_generation (41) with higher book view_generation is accepted,
        // and a submitted child binds session_epoch == 10 (not 25).
        md::BookView next_book = book(1U, 98, 100, 45U);
        next_book.view_generation = 260U;
        next_book.last_applied_sequence = 95U;
        next_book.next_sequence = 96U;
        CandidateRuntimeView same_adj_view = runtime_view(next_book);
        same_adj_view.adjacency_generation = 41U;
        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       ++sequence,
                       RuntimeViewPublishedEvent{InstrumentId{7U}, same_adj_view},
                       ++obs_ns})
                   .command_accepted);
        core.commit_transition();
    }

    // 2d. CandidateTablePublishedEvent rollback restores FIB pointer, candidate_generation, and trace.
    {
        const auto before_fib = core.save_state();
        assert(core.route_kernel().candidate_table_generation() == 1U);
        core.begin_transition();
        assert(core
                   .apply_borrowed(CoreEvent{
                       sequence + 1U,
                       CandidateTablePublishedEvent{fib_v2},
                       obs_ns + 200U})
                   .command_accepted);
        assert(core.route_kernel().candidate_table_generation() == 2U);
        const auto trace_down = core.trace(probe_order, obs_ns);
        assert(trace_down.decision.candidate_table_generation == 2U);
        assert(trace_down.decision.allocations.size() == 1U &&
               trace_down.decision.allocations.front().venue == VenueId{2U});
        core.rollback_transition();

        assert(core.route_kernel().candidate_table_generation() == 1U);
        assert(core.save_state() == before_fib);
        const auto trace_restored = core.trace(probe_order, obs_ns);
        assert(trace_restored.decision.candidate_table_generation == 1U);
        assert(trace_restored.decision.allocations.size() == 1U &&
               trace_restored.decision.allocations.front().venue == VenueId{1U});
    }
}

}  // namespace

int main() {
    aggressive_batch_and_ambiguity_test();
    execution_capacity_suspension_is_durable();
    reordered_and_duplicate_execution_test();
    execution_id_reuse_across_sessions_test();
    cancel_ignores_feed_and_replace_race_test();
    cancel_without_fib_lookup_test();
    deterministic_observation_time_and_monotonic_guard_test();
    execution_probe_slack_and_incremental_rollback_test();
    control_event_rollback_and_fib_standby_test();
    return 0;
}














