#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../src/embedded_forwarder.hpp"
#include <cassert>

#include "sorx/transcript.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace sorx;

std::vector<std::byte> bytes(const std::initializer_list<unsigned> values) {
    std::vector<std::byte> output;
    output.reserve(values.size());
    for (const unsigned value : values) {
        output.push_back(static_cast<std::byte>(value));
    }
    return output;
}

RouteConfig route(const AdminState admin_state) {
    return RouteConfig{
        VenueId{1U},
        InstrumentId{7U},
        "MOCKX_ONE",
        "ALPHA",
        "ALPHA-X1",
        admin_state == AdminState::Down ?
            *RationalConversion::create(2U, 3U) :
            *RationalConversion::create(1U, 1U),
        admin_state == AdminState::Down ?
            *RationalConversion::create(3U, 5U) :
            *RationalConversion::create(1U, 1U),
        VenueCapabilities{true, true},
        Quantity{100U},
        1U,
        1U,
        50U,
        admin_state,
    };
}

std::shared_ptr<const CandidateTable> table(
    const std::uint64_t generation,
    const std::uint64_t revision,
    const AdminState admin_state = AdminState::Up) {
    RouteRib rib;
    std::vector<RouteValidationError> errors;
    assert(rib.replace_all({route(admin_state)}, errors));
    assert(rib.restore_revision(revision));
    FibCompiler compiler;
    return compiler.compile_at_generation(rib, generation);
}

CoreConfiguration configuration() {
    CoreConfiguration config;
    config.maximum_aggressive_venues = 1U;
    config.risk.generation = 17U;
    config.algorithms.push_back({InstrumentId{7U}, RoutingAlgorithm::PricePriority});
    config.risk.instruments.push_back(InstrumentRiskLimit{
        InstrumentId{7U},
        true,
        Quantity{1'000U},
        Quantity{1'000U},
        Notional{10'000'000U},
        Notional{10'000'000U},
        Price{1},
        Price{1'000},
        10U,
        10U,
        Quantity{1'000U},
    });
    config.risk.venues.push_back(VenueRiskLimit{
        VenueId{1U}, true, Quantity{1'000U}});
    return config;
}

md::BookView book(const std::uint64_t view_generation) {
    md::BookView value;
    value.venue = VenueId{1U};
    value.channel = ChannelId{1U};
    value.profile = ProfileId{1U};
    value.instrument = InstrumentId{7U};
    value.feed_session_epoch = 3U;
    value.recovery_generation = 4U;
    value.view_generation = view_generation;
    value.last_applied_sequence = 40U + view_generation;
    value.next_sequence = value.last_applied_sequence + 1U;
    // The two views used below intentionally share all three timestamps. Their
    // ingress sequence, not a wall clock, is the deterministic tie-breaker.
    value.exchange_timestamp_ns = 500;
    value.local_receive_time_ns = 600U;
    value.local_publication_time_ns = 601U;
    value.feed_state = MarketDataState::Live;
    value.trading_state = InstrumentState::Trading;
    assert(value.push_bid(md::Level{Price{99}, Quantity{20U}, 2U}));
    assert(value.push_ask(md::Level{Price{100}, Quantity{20U}, 3U}));
    assert(value.valid());
    return value;
}

CandidateRuntimeView runtime_view(
    const std::uint64_t adjacency_generation,
    const std::uint64_t view_generation) {
    return CandidateRuntimeView{
        VenueId{1U},
        adjacency_generation,
        book(view_generation),
        MarketDataState::Live,
        OrderEntryState::Ready,
        EgressState::Ready,
        InstrumentState::Trading,
        true,
        true,
        true,
    };
}

ApplyResult append(
    detail::EmbeddedForwarder& core,
    std::vector<CoreEvent>& transcript,
    std::uint64_t& sequence,
    CoreEventPayload payload) {
    transcript.push_back(CoreEvent{++sequence, std::move(payload)});
    return core.apply(transcript.back());
}

adapters::NormalizedExecutionReport execution_report(
    const ChildSnapshot& child,
    std::string execution_id,
    const adapters::ExecutionKind kind,
    const adapters::NormalizedOrderStatus status,
    const std::uint64_t last_quantity,
    const std::uint64_t cumulative_quantity,
    const std::uint64_t leaves_quantity) {
    adapters::NormalizedExecutionReport report;
    report.venue = child.venue;
    report.session_epoch = child.session_epoch;
    report.wire_order_id = child.wire_order_id;
    report.execution_id = std::move(execution_id);
    report.durable_report_key = report.execution_id;
    report.kind = kind;
    report.status = status;
    if (last_quantity != 0U) {
        report.last_quantity = Quantity{last_quantity};
        report.last_price = Price{100};
    }
    report.cumulative_quantity = Quantity{cumulative_quantity};
    report.leaves_quantity = Quantity{leaves_quantity};
    report.value_domain = adapters::ExecutionValueDomain::Canonical;
    return report;
}

bool contains_record(
    const ApplyResult& result,
    const DeterministicRecordKind kind) {
    return std::any_of(
        result.records.begin(),
        result.records.end(),
        [kind](const DeterministicRecord& record) {
            return record.kind == kind;
        });
}

void generic_codec_compatibility_test() {
    const std::vector<TranscriptEvent> input{
        {1U, 7U, bytes({1U, 2U})},
        {2U, 9U, bytes({3U})},
    };
    const auto encoded = TranscriptCodec::encode(input);
    assert(TranscriptCodec::decode(encoded) == input);

    const auto replay_once = TranscriptReplay::run(
        input,
        [](const TranscriptEvent& event) {
            auto output = event.payload;
            output.push_back(static_cast<std::byte>(event.kind));
            return output;
        });
    const auto replay_twice = TranscriptReplay::run(
        TranscriptCodec::decode(encoded),
        [](const TranscriptEvent& event) {
            auto output = event.payload;
            output.push_back(static_cast<std::byte>(event.kind));
            return output;
        });
    assert(replay_once == replay_twice);

    bool ordering_failed = false;
    try {
        static_cast<void>(TranscriptCodec::encode(
            std::vector<TranscriptEvent>{{2U, 1U, {}}, {2U, 2U, {}}}));
    } catch (const std::invalid_argument&) {
        ordering_failed = true;
    }
    assert(ordering_failed);
}

void deterministic_core_replay_test() {
    const auto initial_table = table(1U, 1U);
    detail::EmbeddedForwarder recorder(configuration(), initial_table);
    std::vector<CoreEvent> events;
    std::uint64_t sequence = 0U;

    assert(append(
               recorder,
               events,
               sequence,
               OrderEntrySessionEvent{
                   VenueId{1U}, 1U, OrderEntryState::Ready})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               RuntimeViewPublishedEvent{
                   InstrumentId{7U}, runtime_view(10U, 100U)})
               .command_accepted);

    // Management events and route-admin publications are normalized inputs,
    // and therefore have deterministic positions in the same transcript.
    assert(append(
               recorder,
               events,
               sequence,
               KillSwitchEvent{true, "operator hold"})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               KillSwitchEvent{false, "operator release"})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               RoutingGateEvent{false})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               RoutingGateEvent{true})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               CandidateTablePublishedEvent{
                   table(2U, 2U, AdminState::Down)})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               CandidateTablePublishedEvent{
                   table(3U, 3U, AdminState::Up)})
               .command_accepted);

    assert(append(
               recorder,
               events,
               sequence,
               OrderEntrySessionEvent{
                   VenueId{1U}, 1U, OrderEntryState::Disconnected})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               OrderEntrySessionEvent{
                   VenueId{1U}, 2U, OrderEntryState::Ready})
               .command_accepted);
    assert(append(
               recorder,
               events,
               sequence,
               RuntimeViewPublishedEvent{
                   InstrumentId{7U}, runtime_view(13U, 101U)})
               .command_accepted);

    const ParentOrder parent{
        ParentOrderId{70U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{15U},
        Price{100},
        RoutingIntent::AggressiveIOC,
    };
    const ApplyResult submitted = append(
        recorder, events, sequence, ParentSubmitEvent{parent});
    assert(submitted.command_accepted);
    assert(submitted.effects.size() == 1U);
    assert(!submitted.reports.empty());
    assert(contains_record(submitted, DeterministicRecordKind::RouteDecision));
    assert(contains_record(
        submitted, DeterministicRecordKind::RiskReservationCreated));

    const ChildSnapshot child = recorder.snapshot().children.front();
    const auto& intent =
        std::get<DispatchNewEffect>(submitted.effects.front()).intent;
    const DispatchStartedEvent started{
        child.id,
        adapters::DispatchAttemptKind::New,
        1U,
        intent.venue,
        intent.session_epoch,
        intent.wire_order_id,
    };
    assert(append(recorder, events, sequence, started).command_accepted);

    adapters::LocalDispatchResult local;
    local.child = child.id;
    local.state = adapters::LocalDispatchState::AcceptedLocally;
    local.detail = "queued by normalized session";
    local.kind = adapters::DispatchAttemptKind::New;
    local.attempt_id = 1U;
    local.venue = intent.venue;
    local.session_epoch = intent.session_epoch;
    local.wire_order_id = intent.wire_order_id;
    assert(append(
               recorder, events, sequence, LocalDispatchEvent{local})
               .command_accepted);

    const auto acknowledged = execution_report(
        child,
        "ACK-1",
        adapters::ExecutionKind::Acknowledged,
        adapters::NormalizedOrderStatus::Working,
        0U,
        0U,
        15U);
    assert(append(
               recorder,
               events,
               sequence,
               ExecutionReportEvent{acknowledged})
               .command_accepted);

    const auto third = execution_report(
        child,
        "TRADE-3",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::Filled,
        5U,
        15U,
        0U);
    const auto second = execution_report(
        child,
        "TRADE-2",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::PartiallyFilled,
        5U,
        10U,
        5U);
    const auto first = execution_report(
        child,
        "TRADE-1",
        adapters::ExecutionKind::Trade,
        adapters::NormalizedOrderStatus::PartiallyFilled,
        5U,
        5U,
        10U);

    assert(append(
               recorder, events, sequence, ExecutionReportEvent{third})
               .command_accepted);
    assert(append(
               recorder, events, sequence, ExecutionReportEvent{second})
               .command_accepted);
    assert(append(
               recorder, events, sequence, ExecutionReportEvent{third})
               .command_accepted);
    assert(recorder.snapshot().parents.front().cumulative_filled == Quantity{});

    const ApplyResult drained = append(
        recorder, events, sequence, ExecutionReportEvent{first});
    assert(drained.command_accepted);
    assert(!drained.reports.empty());
    assert(contains_record(
        drained, DeterministicRecordKind::RiskReservationReleased));
    assert(recorder.snapshot().parents.front().cumulative_filled ==
           Quantity{15U});
    assert(recorder.snapshot().parents.front().state == ParentState::Filled);

    // Cover the remaining normalized variants. Terminal/no-op outcomes are
    // still part of the deterministic output and must replay identically.
    static_cast<void>(append(
        recorder,
        events,
        sequence,
        ParentReplaceEvent{ParentReplace{parent.id, Quantity{16U}, Price{100}}}));
    static_cast<void>(append(
        recorder, events, sequence, ParentCancelEvent{parent.id}));
    static_cast<void>(append(
        recorder,
        events,
        sequence,
        DispatchTimeoutEvent{child.id, "late timeout"}));
    static_cast<void>(append(
        recorder,
        events,
        sequence,
        ReconciliationEvent{
            child.id, ReconciliationDisposition::TerminalFilled, Quantity{15U}}));

    const std::vector<std::byte> recorded_final_state = recorder.save_state();
    const std::vector<std::byte> encoded =
        CoreEventTranscriptCodec::encode(events);
    const std::vector<CoreEvent> decoded =
        CoreEventTranscriptCodec::decode(encoded);
    assert(decoded.size() == events.size());
    assert(CoreEventTranscriptCodec::encode(decoded) == encoded);

    const auto& first_view =
        std::get<RuntimeViewPublishedEvent>(decoded[1U].payload).view;
    const auto& second_view =
        std::get<RuntimeViewPublishedEvent>(decoded[10U].payload).view;
    assert(first_view.book->exchange_timestamp_ns ==
           second_view.book->exchange_timestamp_ns);
    assert(decoded[1U].ingress_sequence < decoded[10U].ingress_sequence);
    assert(second_view.book->view_generation == 101U);

    detail::EmbeddedForwarder replay_one(configuration(), initial_table);
    detail::EmbeddedForwarder replay_two(configuration(), initial_table);
    const CoreReplayImage image_one =
        CoreTranscriptReplay::run_encoded(replay_one, encoded);
    const CoreReplayImage image_two =
        CoreTranscriptReplay::run(replay_two, decoded);
    assert(image_one == image_two);
    assert(image_one.final_state == recorded_final_state);
    assert(replay_one.save_state() == replay_two.save_state());
    assert(replay_one.snapshot().parents.front().cumulative_filled ==
           Quantity{15U});
    assert(replay_one.snapshot().parents.front().explicit_remainder ==
           Quantity{});

    const auto outcomes = TranscriptCodec::decode(image_one.outcome_transcript);
    assert(outcomes.size() == events.size());
    assert(std::all_of(
        outcomes.begin(),
        outcomes.end(),
        [](const TranscriptEvent& outcome) {
            return !outcome.payload.empty();
        }));
}

void fail_closed_test() {
    const auto initial_table = table(1U, 1U);
    const std::vector<CoreEvent> input{
        CoreEvent{
            1U,
            OrderEntrySessionEvent{
                VenueId{1U}, 1U, OrderEntryState::Ready}},
    };
    const auto encoded = CoreEventTranscriptCodec::encode(input);

    auto corrupted = encoded;
    corrupted.back() ^= std::byte{1U};
    detail::EmbeddedForwarder corruption_target(configuration(), initial_table);
    const auto before_corruption = corruption_target.save_state();
    bool checksum_failed = false;
    try {
        static_cast<void>(
            CoreTranscriptReplay::run_encoded(corruption_target, corrupted));
    } catch (const std::runtime_error&) {
        checksum_failed = true;
    }
    assert(checksum_failed);
    assert(corruption_target.save_state() == before_corruption);

    const auto unknown = TranscriptCodec::encode(
        std::vector<TranscriptEvent>{{1U, 65'535U, {}}});
    detail::EmbeddedForwarder unknown_target(configuration(), initial_table);
    const auto before_unknown = unknown_target.save_state();
    bool unknown_failed = false;
    try {
        static_cast<void>(
            CoreTranscriptReplay::run_encoded(unknown_target, unknown));
    } catch (const std::runtime_error&) {
        unknown_failed = true;
    }
    assert(unknown_failed);
    assert(unknown_target.save_state() == before_unknown);

    auto invalid_frames = TranscriptCodec::decode(encoded);
    invalid_frames.front().payload.back() = std::byte{0xffU};
    const auto invalid_enum = TranscriptCodec::encode(invalid_frames);
    bool enum_failed = false;
    try {
        static_cast<void>(CoreEventTranscriptCodec::decode(invalid_enum));
    } catch (const std::runtime_error&) {
        enum_failed = true;
    }
    assert(enum_failed);

    detail::EmbeddedForwarder gap_target(configuration(), initial_table);
    const auto before_gap = gap_target.save_state();
    bool gap_failed = false;
    try {
        static_cast<void>(CoreTranscriptReplay::run(
            gap_target,
            std::vector<CoreEvent>{
                CoreEvent{2U, KillSwitchEvent{true, "sequence gap"}},
            }));
    } catch (const std::invalid_argument&) {
        gap_failed = true;
    }
    assert(gap_failed);
    assert(gap_target.save_state() == before_gap);

    // Schema v3 (pre-#37) and future schema headers must fail closed before mutation.
    for (const std::uint16_t bad_version : {std::uint16_t{0U}, std::uint16_t{3U}, std::uint16_t{5U}}) {
        auto incompatible = encoded;
        incompatible[4U] = static_cast<std::byte>((bad_version >> 8U) & 0xffU);
        incompatible[5U] = static_cast<std::byte>(bad_version & 0xffU);
        detail::EmbeddedForwarder version_target(configuration(), initial_table);
        const auto before_version = version_target.save_state();
        bool version_failed = false;
        try {
            static_cast<void>(
                CoreTranscriptReplay::run_encoded(version_target, incompatible));
        } catch (const std::runtime_error&) {
            version_failed = true;
        }
        assert(version_failed);
        assert(version_target.save_state() == before_version);
    }

    // Version-aware journal DeterministicRecord audit decoder tests (including
    // RuntimeViewPublished type 14 -> transcript kind 5 and ExecutionReportObserved type 9).
    {
        const CoreEvent view_event{
            2U,
            RuntimeViewPublishedEvent{InstrumentId{7U}, runtime_view(10U, 100U)},
            123'456'789ULL,
        };
        const auto view_payload = CoreEventTranscriptCodec::encode_payload(view_event);
        const auto decoded_view = CoreEventTranscriptCodec::decode_audit_record(
            static_cast<std::uint16_t>(DeterministicRecordKind::RuntimeViewPublished),
            kDeterministicRecordVersion,
            2U,
            view_payload);
        assert(decoded_view.has_value());
        assert(decoded_view->ingress_sequence == 2U);
        assert(decoded_view->observation_time_ns == 123'456'789ULL);
        assert(std::holds_alternative<RuntimeViewPublishedEvent>(decoded_view->payload));

        // Derived output records return std::nullopt rather than failing.
        for (const DeterministicRecordKind derived : {
                 DeterministicRecordKind::RouteDecision,
                 DeterministicRecordKind::RiskReservationCreated,
                 DeterministicRecordKind::RiskReservationReleased,
                 DeterministicRecordKind::ChildPrepared,
                 DeterministicRecordKind::ParentTerminal,
                 DeterministicRecordKind::ChildTerminal,
                 DeterministicRecordKind::ExecutionCanonicalized,
             }) {
            assert(!CoreEventTranscriptCodec::decode_audit_record(
                        static_cast<std::uint16_t>(derived),
                        kDeterministicRecordVersion,
                        2U,
                        {})
                        .has_value());
        }

        // Legacy v1 audit records fail closed.
        bool v1_audit_failed = false;
        try {
            static_cast<void>(CoreEventTranscriptCodec::decode_audit_record(
                static_cast<std::uint16_t>(DeterministicRecordKind::RuntimeViewPublished),
                1U,
                2U,
                view_payload));
        } catch (const std::runtime_error&) {
            v1_audit_failed = true;
        }
        assert(v1_audit_failed);

        // Trailing bytes in audit payload fail closed.
        auto trailing_payload = view_payload;
        trailing_payload.push_back(std::byte{0U});
        bool trailing_failed = false;
        try {
            static_cast<void>(CoreEventTranscriptCodec::decode_audit_record(
                static_cast<std::uint16_t>(DeterministicRecordKind::RuntimeViewPublished),
                kDeterministicRecordVersion,
                2U,
                trailing_payload));
        } catch (const std::runtime_error&) {
            trailing_failed = true;
        }
        assert(trailing_failed);
    }
}

std::shared_ptr<const CandidateTable> two_venue_table() {
    RouteConfig first = route(AdminState::Up);
    RouteConfig second = first;
    second.venue = VenueId{2U};
    second.venue_name = "MOCKX_TWO";
    second.wire_symbol = "ALPHA-X2";
    second.aggressive_priority = 2U;
    second.passive_priority = 2U;
    second.configured_latency_ns = 75U;
    RouteRib rib;
    std::vector<RouteValidationError> errors;
    assert(rib.replace_all({first, second}, errors));
    FibCompiler compiler;
    return compiler.compile_at_generation(rib, 1U);
}

CoreConfiguration two_venue_configuration() {
    CoreConfiguration config = configuration();
    config.maximum_aggressive_venues = 2U;
    config.risk.venues.push_back(VenueRiskLimit{
        VenueId{2U}, true, Quantity{1'000U}});
    return config;
}

CandidateRuntimeView finite_age_view(
    const VenueId venue,
    const std::uint64_t adjacency_generation,
    const std::uint64_t view_generation,
    const std::int64_t bid_price,
    const std::int64_t ask_price,
    const std::uint64_t depth,
    const std::uint64_t receive_time_ns,
    const std::uint64_t maximum_quote_age_ns) {
    md::BookView value;
    value.venue = venue;
    value.channel = ChannelId{venue.value()};
    value.profile = ProfileId{1U};
    value.instrument = InstrumentId{7U};
    value.feed_session_epoch = 3U;
    value.recovery_generation = 4U;
    value.view_generation = view_generation;
    value.last_applied_sequence = 40U + view_generation;
    value.next_sequence = value.last_applied_sequence + 1U;
    value.exchange_timestamp_ns = static_cast<std::int64_t>(receive_time_ns);
    value.local_receive_time_ns = receive_time_ns;
    value.local_publication_time_ns = receive_time_ns + 500U;
    value.feed_state = MarketDataState::Live;
    value.trading_state = InstrumentState::Trading;
    assert(value.push_bid(md::Level{Price{bid_price}, Quantity{depth}, 1U}));
    assert(value.push_ask(md::Level{Price{ask_price}, Quantity{depth}, 1U}));
    assert(value.valid());
    return CandidateRuntimeView{
        venue,
        adjacency_generation,
        value,
        MarketDataState::Live,
        OrderEntryState::Ready,
        EgressState::Ready,
        InstrumentState::Trading,
        true,
        true,
        true,
        maximum_quote_age_ns,
    };
}

ApplyResult append_stamped(
    detail::EmbeddedForwarder& core,
    std::vector<CoreEvent>& transcript,
    std::uint64_t& sequence,
    const std::uint64_t observation_time_ns,
    CoreEventPayload payload) {
    transcript.push_back(
        CoreEvent{++sequence, std::move(payload), observation_time_ns});
    return core.apply(transcript.back());
}

void finite_quote_age_replay_invariance_test() {
    constexpr std::uint64_t kMaxQuoteAgeNs = 2'000'000ULL;  // 2 ms
    constexpr std::uint64_t kReceiveNs = 10'000'000ULL;
    const auto fib = two_venue_table();
    detail::EmbeddedForwarder recorder(two_venue_configuration(), fib);
    std::vector<CoreEvent> events;
    std::uint64_t sequence = 0U;

    // Equal timestamps on consecutive control events are accepted.
    assert(append_stamped(
               recorder,
               events,
               sequence,
               10'000'500ULL,
               OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Ready})
               .command_accepted);
    assert(append_stamped(
               recorder,
               events,
               sequence,
               10'000'500ULL,
               OrderEntrySessionEvent{VenueId{2U}, 1U, OrderEntryState::Ready})
               .command_accepted);
    assert(append_stamped(
               recorder,
               events,
               sequence,
               10'001'000ULL,
               RuntimeViewPublishedEvent{
                   InstrumentId{7U},
                   finite_age_view(
                       VenueId{1U}, 1U, 1U, 98, 99, 10U, kReceiveNs, kMaxQuoteAgeNs)})
               .command_accepted);
    assert(append_stamped(
               recorder,
               events,
               sequence,
               10'001'000ULL,
               RuntimeViewPublishedEvent{
                   InstrumentId{7U},
                   finite_age_view(
                       VenueId{2U}, 1U, 1U, 98, 100, 10U, kReceiveNs, kMaxQuoteAgeNs)})
               .command_accepted);

    // 1. Fresh aggressive sweep across both venues at age = 1.5 ms <= 2.0 ms.
    const ParentOrder sweep{
        ParentOrderId{101U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{15U},
        Price{100},
        RoutingIntent::AggressiveIOC,
    };
    const ApplyResult sweep_submitted = append_stamped(
        recorder, events, sequence, 11'500'000ULL, ParentSubmitEvent{sweep});
    assert(sweep_submitted.command_accepted);
    assert(sweep_submitted.effects.size() == 2U);
    assert(sweep_submitted.reports.size() == 1U);
    assert(sweep_submitted.reports.front().kind == ParentReportKind::RoutePlanned);

    // 2. Passive GTC order -> working -> cancel-then-reroute replace triggered
    // at age = 1.9 ms <= 2.0 ms.
    const ParentOrder passive{
        ParentOrderId{102U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{5U},
        Price{97},
        RoutingIntent::PassiveGTC,
    };
    const ApplyResult passive_submitted = append_stamped(
        recorder, events, sequence, 11'500'000ULL, ParentSubmitEvent{passive});
    assert(passive_submitted.command_accepted);
    assert(passive_submitted.effects.size() == 1U);
    const auto& passive_intent =
        std::get<DispatchNewEffect>(passive_submitted.effects.front()).intent;
    assert(append_stamped(
               recorder,
               events,
               sequence,
               11'550'000ULL,
               DispatchStartedEvent{
                   passive_intent.child,
                   adapters::DispatchAttemptKind::New,
                   1U,
                   passive_intent.venue,
                   passive_intent.session_epoch,
                   passive_intent.wire_order_id,
               })
               .command_accepted);
    adapters::LocalDispatchResult passive_local;
    passive_local.child = passive_intent.child;
    passive_local.state = adapters::LocalDispatchState::AcceptedLocally;
    passive_local.kind = adapters::DispatchAttemptKind::New;
    passive_local.attempt_id = 1U;
    passive_local.venue = passive_intent.venue;
    passive_local.session_epoch = passive_intent.session_epoch;
    passive_local.wire_order_id = passive_intent.wire_order_id;
    assert(append_stamped(
               recorder,
               events,
               sequence,
               11'560'000ULL,
               LocalDispatchEvent{passive_local})
               .command_accepted);

    const auto snap_before_replace = recorder.snapshot();
    const auto it_passive = std::find_if(
        snap_before_replace.children.begin(),
        snap_before_replace.children.end(),
        [&](const ChildSnapshot& c) { return c.id == passive_intent.child; });
    assert(it_passive != snap_before_replace.children.end());
    assert(append_stamped(
               recorder,
               events,
               sequence,
               11'570'000ULL,
               ExecutionReportEvent{execution_report(
                   *it_passive,
                   "ACK-PASSIVE",
                   adapters::ExecutionKind::Acknowledged,
                   adapters::NormalizedOrderStatus::Working,
                   0U,
                   0U,
                   5U)})
               .command_accepted);

    const ApplyResult replace_requested = append_stamped(
        recorder,
        events,
        sequence,
        11'600'000ULL,
        ParentReplaceEvent{ParentReplace{passive.id, Quantity{8U}, Price{97}}});
    assert(replace_requested.command_accepted);
    assert(replace_requested.effects.size() == 1U);
    const auto& cancel_intent =
        std::get<DispatchCancelEffect>(replace_requested.effects.front()).intent;
    assert(append_stamped(
               recorder,
               events,
               sequence,
               11'650'000ULL,
               DispatchStartedEvent{
                   cancel_intent.child,
                   adapters::DispatchAttemptKind::Cancel,
                   2U,
                   cancel_intent.venue,
                   cancel_intent.session_epoch,
                   cancel_intent.cancel_wire_order_id,
               })
               .command_accepted);
    adapters::LocalDispatchResult cancel_local;
    cancel_local.child = cancel_intent.child;
    cancel_local.state = adapters::LocalDispatchState::AcceptedLocally;
    cancel_local.kind = adapters::DispatchAttemptKind::Cancel;
    cancel_local.attempt_id = 2U;
    cancel_local.venue = cancel_intent.venue;
    cancel_local.session_epoch = cancel_intent.session_epoch;
    cancel_local.wire_order_id = cancel_intent.cancel_wire_order_id;
    assert(append_stamped(
               recorder,
               events,
               sequence,
               11'660'000ULL,
               LocalDispatchEvent{cancel_local})
               .command_accepted);

    const ApplyResult replacement_routed = append_stamped(
        recorder,
        events,
        sequence,
        11'900'000ULL,
        ExecutionReportEvent{execution_report(
            *it_passive,
            "CXL-PASSIVE",
            adapters::ExecutionKind::Canceled,
            adapters::NormalizedOrderStatus::Canceled,
            0U,
            0U,
            0U)});
    assert(replacement_routed.command_accepted);
    assert(replacement_routed.effects.size() == 1U);
    const std::string recorded_replacement_wire_id =
        std::get<DispatchNewEffect>(replacement_routed.effects.front())
            .intent.wire_order_id;
    assert(!recorded_replacement_wire_id.empty());

    // 3. Past maximum_quote_age_ns (age = 2,000,001 ns > 2,000,000 ns):
    // quote is deterministically stale.
    const ParentOrder stale_order{
        ParentOrderId{103U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{2U},
        Price{100},
        RoutingIntent::AggressiveIOC,
    };
    const ApplyResult stale_submitted = append_stamped(
        recorder,
        events,
        sequence,
        kReceiveNs + kMaxQuoteAgeNs + 1ULL,
        ParentSubmitEvent{stale_order});
    assert(stale_submitted.command_accepted);
    assert(stale_submitted.effects.empty());
    assert(stale_submitted.reports.size() == 1U);
    assert(stale_submitted.reports.front().state == ParentState::Rejected);

    // Snapshot trace() uses recorded last_observation_time_ns (stale), while an
    // explicit in-window observed_at_ns evaluates fresh without touching host clocks.
    const ParentOrder probe{
        ParentOrderId{104U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{2U},
        Price{100},
        RoutingIntent::AggressiveIOC,
    };
    const RouteTrace default_trace = recorder.trace(probe);
    assert(!default_trace.decision.accepted());
    assert(default_trace.decision.exclusions.size() == 2U);
    assert(default_trace.decision.exclusions[0].reason ==
           CandidateExclusionReason::StaleBook);
    assert(recorder.trace(probe, kReceiveNs + kMaxQuoteAgeNs).decision.accepted());

    const auto recorded_state = recorder.save_state();
    const auto encoded = CoreEventTranscriptCodec::encode(events);
    const auto decoded = CoreEventTranscriptCodec::decode(encoded);
    assert(decoded.size() == events.size());
    for (std::size_t i = 0U; i < events.size(); ++i) {
        assert(decoded[i].observation_time_ns == events[i].observation_time_ns);
    }

    // Advance real host monotonic clock far past the 2 ms maximum_quote_age_ns.
    std::this_thread::sleep_for(std::chrono::milliseconds{15});

    detail::EmbeddedForwarder replay_encoded_core(two_venue_configuration(), fib);
    detail::EmbeddedForwarder replay_decoded_core(two_venue_configuration(), fib);
    const CoreReplayImage image_encoded =
        CoreTranscriptReplay::run_encoded(replay_encoded_core, encoded);
    const CoreReplayImage image_decoded =
        CoreTranscriptReplay::run(replay_decoded_core, decoded);
    assert(image_encoded == image_decoded);
    assert(image_encoded.final_state == recorded_state);
    assert(!replay_encoded_core.trace(probe).decision.accepted());
    assert(replay_encoded_core.trace(probe, kReceiveNs + kMaxQuoteAgeNs)
               .decision.accepted());
}

void post_restart_saved_replacement_replay_test() {
    constexpr std::uint64_t kMaxQuoteAgeNs = 2'000'000ULL;
    const auto fib = table(1U, 1U);
    detail::EmbeddedForwarder before_crash(configuration(), fib);
    std::uint64_t pre_seq = 0U;

    assert(before_crash
               .apply(CoreEvent{
                   ++pre_seq,
                   OrderEntrySessionEvent{
                       VenueId{1U}, 1U, OrderEntryState::Ready},
                   1'000'000ULL})
               .command_accepted);
    assert(before_crash
               .apply(CoreEvent{
                   ++pre_seq,
                   RuntimeViewPublishedEvent{
                       InstrumentId{7U},
                       finite_age_view(
                           VenueId{1U},
                           1U,
                           1U,
                           98,
                           100,
                           20U,
                           1'000'000ULL,
                           kMaxQuoteAgeNs)},
                   1'001'000ULL})
               .command_accepted);

    const ParentOrder original_order{
        ParentOrderId{201U},
        InstrumentId{7U},
        Side::Buy,
        Quantity{5U},
        Price{97},
        RoutingIntent::PassiveGTC,
    };
    const auto sub = before_crash.apply(
        CoreEvent{++pre_seq, ParentSubmitEvent{original_order}, 1'100'000ULL});
    assert(sub.command_accepted && sub.effects.size() == 1U);
    const auto& orig_intent =
        std::get<DispatchNewEffect>(sub.effects.front()).intent;
    assert(before_crash
               .apply(CoreEvent{
                   ++pre_seq,
                   DispatchStartedEvent{
                       orig_intent.child,
                       adapters::DispatchAttemptKind::New,
                       1U,
                       orig_intent.venue,
                       orig_intent.session_epoch,
                       orig_intent.wire_order_id,
                   },
                   1'110'000ULL})
               .command_accepted);
    adapters::LocalDispatchResult orig_local;
    orig_local.child = orig_intent.child;
    orig_local.state = adapters::LocalDispatchState::AcceptedLocally;
    orig_local.kind = adapters::DispatchAttemptKind::New;
    orig_local.attempt_id = 1U;
    orig_local.venue = orig_intent.venue;
    orig_local.session_epoch = orig_intent.session_epoch;
    orig_local.wire_order_id = orig_intent.wire_order_id;
    assert(before_crash
               .apply(CoreEvent{
                   ++pre_seq, LocalDispatchEvent{orig_local}, 1'120'000ULL})
               .command_accepted);
    const ChildSnapshot working_child =
        before_crash.snapshot().children.front();
    assert(before_crash
               .apply(CoreEvent{
                   ++pre_seq,
                   ExecutionReportEvent{execution_report(
                       working_child,
                       "ACK-201",
                       adapters::ExecutionKind::Acknowledged,
                       adapters::NormalizedOrderStatus::Working,
                       0U,
                       0U,
                       5U)},
                   1'130'000ULL})
               .command_accepted);

    // Enter ReplacePending before crash/checkpoint.
    const auto rep = before_crash.apply(CoreEvent{
        ++pre_seq,
        ParentReplaceEvent{
            ParentReplace{original_order.id, Quantity{9U}, Price{97}}},
        1'200'000ULL});
    assert(rep.command_accepted && rep.effects.size() == 1U);
    const auto checkpoint = before_crash.save_state();

    // Start BOTH runs from the identical checkpoint and enter recovery_only
    // (mirroring SorRuntime::Impl::initialize_on_coordinator). Also simulate a
    // post-reboot CLOCK_MONOTONIC epoch starting below pre-crash timestamps.
    detail::EmbeddedForwarder recorder(configuration(), fib);
    recorder.restore_state(checkpoint);
    recorder.begin_recovery();
    assert(recorder.last_observation_time_ns() == 0U);
    assert(!recorder.recovery_consistent());

    detail::EmbeddedForwarder replayer(configuration(), fib);
    replayer.restore_state(checkpoint);
    replayer.begin_recovery();

    std::vector<CoreEvent> post_restart_events;
    std::uint64_t seq = recorder.snapshot().last_ingress_sequence;

    // Reconcile the CancelPending child as TerminalCanceled during recovery:
    // the replacement MUST stay held until RoutingGateEvent{true}.
    const ApplyResult reconciled = append_stamped(
        recorder,
        post_restart_events,
        seq,
        500'000ULL,
        ReconciliationEvent{
            working_child.id,
            ReconciliationDisposition::TerminalCanceled,
            Quantity{}});
    assert(reconciled.command_accepted);
    assert(reconciled.effects.empty());
    assert(recorder.snapshot().parents.front().state == ParentState::Routing);
    assert(recorder.snapshot().parents.front().pending_replace.has_value());

    // Publish post-reboot session (epoch 2) and fresh finite-age book.
    assert(append_stamped(
               recorder,
               post_restart_events,
               seq,
               510'000ULL,
               OrderEntrySessionEvent{VenueId{1U}, 2U, OrderEntryState::Ready})
               .command_accepted);
    assert(append_stamped(
               recorder,
               post_restart_events,
               seq,
               520'000ULL,
               RuntimeViewPublishedEvent{
                   InstrumentId{7U},
                   finite_age_view(
                       VenueId{1U},
                       5U,
                       10U,
                       98,
                       100,
                       20U,
                       515'000ULL,
                       kMaxQuoteAgeNs)})
               .command_accepted);
    assert(recorder.recovery_consistent());
    assert(!recorder.recovery_consistent(515'000ULL + kMaxQuoteAgeNs + 1ULL));

    // RoutingGateEvent{true} exits recovery_only and executes release_saved_replacement().
    const ApplyResult gate_opened = append_stamped(
        recorder,
        post_restart_events,
        seq,
        1'500'000ULL,
        RoutingGateEvent{true});
    assert(gate_opened.command_accepted);
    assert(gate_opened.effects.size() == 1U);
    const auto& replacement_intent =
        std::get<DispatchNewEffect>(gate_opened.effects.front()).intent;
    assert(replacement_intent.parent == original_order.id);
    assert(replacement_intent.quantity == Quantity{9U});
    assert(replacement_intent.session_epoch == 2U);
    assert(!replacement_intent.wire_order_id.empty());
    assert(gate_opened.reports.size() == 1U);
    assert(gate_opened.reports.front().parent == original_order.id);
    assert(gate_opened.reports.front().state == ParentState::Active);

    const auto encoded = CoreEventTranscriptCodec::encode(post_restart_events);
    std::this_thread::sleep_for(std::chrono::milliseconds{15});

    const CoreReplayImage replayed =
        CoreTranscriptReplay::run_encoded(replayer, encoded);
    assert(replayed.final_state == recorder.save_state());
    assert(replayer.snapshot().children.back().wire_order_id ==
           replacement_intent.wire_order_id);
    assert(replayer.snapshot().parents.front().state == ParentState::Active);

    // Companion check: if RoutingGateEvent{true} arrives after quote expiry,
    // release_saved_replacement() deterministically rejects the saved replacement.
    detail::EmbeddedForwarder stale_gate_recorder(configuration(), fib);
    stale_gate_recorder.restore_state(checkpoint);
    stale_gate_recorder.begin_recovery();
    auto stale_events = post_restart_events;
    stale_events.back().observation_time_ns =
        515'000ULL + kMaxQuoteAgeNs + 1ULL;
    const auto stale_encoded = CoreEventTranscriptCodec::encode(stale_events);
    const CoreReplayImage stale_first =
        CoreTranscriptReplay::run_encoded(stale_gate_recorder, stale_encoded);
    assert(stale_gate_recorder.snapshot().parents.front().state ==
           ParentState::Rejected);

    detail::EmbeddedForwarder stale_gate_replayer(configuration(), fib);
    stale_gate_replayer.restore_state(checkpoint);
    stale_gate_replayer.begin_recovery();
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    const CoreReplayImage stale_second =
        CoreTranscriptReplay::run_encoded(stale_gate_replayer, stale_encoded);
    assert(stale_first == stale_second);
}

}  // namespace

int main() {
    generic_codec_compatibility_test();
    deterministic_core_replay_test();
    fail_closed_test();
    finite_quote_age_replay_invariance_test();
    post_restart_saved_replacement_replay_test();
    return 0;
}






