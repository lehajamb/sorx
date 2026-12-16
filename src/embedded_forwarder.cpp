#include "embedded_forwarder.hpp"
#include "sorx/dataplane/route_kernel.hpp"
#include "sorx/transcript.hpp"
#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace sorx::detail {
namespace {
using namespace dataplane;
using adapters::DispatchAttemptKind;
using adapters::WireIdentityFactory;
using adapters::WireProfileIdentity;

class DirectCoreTestWireIdentityFactory final
    : public adapters::WireIdentityFactory {
public:
    explicit DirectCoreTestWireIdentityFactory(
        const std::shared_ptr<const CandidateTable>& candidates) {
        std::set<VenueId> venues;
        if (candidates) {
            for (const auto& set : candidates->entries()) {
                for (const auto& candidate : set.candidates) {
                    venues.insert(candidate.venue);
                }
            }
        }
        profiles_.reserve(venues.size());
        for (const VenueId venue : venues) {
            profiles_.push_back(adapters::WireProfileIdentity{
                venue,
                ProfileId{venue.value()},
                "DIRECT_CORE_TEST_PROFILE",
                "DIRECT_CORE_TEST_SESSION_" +
                    std::to_string(venue.value()),
                "DIRECT_CORE_TEST_DICTIONARY",
                "DIRECT_CORE_TEST_SENDER",
                "DIRECT_CORE_TEST_TARGET_" +
                    std::to_string(venue.value()),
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
        std::array<char, adapters::kMaximumWireOrderIdLength> bytes;
        const auto n = write_attempt(
            request.profile, request.kind, request.child, request.parent,
            request.parent_revision, request.session_epoch,
            request.cancel_attempt_ordinal, bytes);
        result.ok = n != 0;
        result.wire_order_id.assign(bytes.data(), n);
        return result;
    }

    std::size_t write(const WireProfileIdentity& profile, DispatchAttemptKind kind, ChildOrderId child,
                      ParentOrderId parent, std::uint64_t revision, std::uint64_t epoch,
                      std::span<char> output) const override {
        return write_attempt(profile, kind, child, parent, revision, epoch, 1U, output);
    }

    std::size_t write_attempt(const WireProfileIdentity& profile, DispatchAttemptKind kind,
                              ChildOrderId child, ParentOrderId parent,
                              std::uint64_t revision, std::uint64_t epoch,
                              std::uint64_t cancel_ordinal,
                              std::span<char> output) const override {
        if (std::find(profiles_.begin(), profiles_.end(), profile) == profiles_.end() ||
            !child || !parent || !revision || !epoch || output.empty() ||
            (kind == DispatchAttemptKind::Cancel && cancel_ordinal == 0U) ||
            (kind != DispatchAttemptKind::New && kind != DispatchAttemptKind::Cancel)) return 0;
        char* next = output.data();
        char* const end = next + output.size();
        *next++ = kind == DispatchAttemptKind::New ? 'N' : 'C';
        for (auto number : {epoch, revision, child.value()}) {
            if (next != output.data() + 1U) {
                if (next == end) return 0;
                *next++ = '-';
            }
            const auto digits = std::to_chars(next, end, number);
            if (digits.ec != std::errc{}) return 0;
            next = digits.ptr;
        }
        if (kind == DispatchAttemptKind::Cancel && cancel_ordinal > 1U) {
            if (next == end) return 0;
            *next++ = '-';
            const auto digits = std::to_chars(next, end, cancel_ordinal);
            if (digits.ec != std::errc{}) return 0;
            next = digits.ptr;
        }
        return static_cast<std::size_t>(next - output.data());
    }

private:
    std::vector<adapters::WireProfileIdentity> profiles_;
};

struct VenueConnection {
    const WireProfileIdentity* profile{};
    const WireIdentityFactory* factory{};
    std::uint64_t epoch{1};
    OrderEntryState state{OrderEntryState::Disconnected};
    bool published{};
    std::map<InstrumentId, std::string> symbols;
    std::uint64_t credit_generation{1};
    std::uint32_t normal_credits{std::numeric_limits<std::uint32_t>::max()};
    std::uint32_t cancel_credits{std::numeric_limits<std::uint32_t>::max()};
};

std::string_view wire_string(const InlineWireIdentity& id) {
    return {reinterpret_cast<const char*>(id.bytes.data()), id.size};
}

WireIdentityPlanStatus wire_id(const WireIdentityPlanRequest& request,
                               InlineWireIdentity& id, DispatchAttemptKind kind) noexcept {
    const auto& venue = *static_cast<const VenueConnection*>(request.context);
    try {
        const auto size = venue.factory->write_attempt(*venue.profile, kind, request.child_order_id,
            request.parent, request.parent_revision, request.venue_session_epoch,
            request.cancel_attempt_ordinal,
            {reinterpret_cast<char*>(id.bytes.data()), id.bytes.size()});
        if (size == 0 || size > id.bytes.size()) return WireIdentityPlanStatus::InvalidOutput;
        id.size = static_cast<std::uint8_t>(size);
        return WireIdentityPlanStatus::Planned;
    } catch (const std::exception&) {
        return WireIdentityPlanStatus::InvalidOutput;
    }
}

WireIdentityPlanStatus plan_new(const WireIdentityPlanRequest& request, InlineWireIdentity& id) noexcept {
    return wire_id(request, id, DispatchAttemptKind::New);
}

WireIdentityPlanStatus plan_cancel(const WireIdentityPlanRequest& request, InlineWireIdentity& id) noexcept {
    return wire_id(request, id, DispatchAttemptKind::Cancel);
}

AppliedTransaction rejected(CommandError error = CommandError::InvalidCommand, bool before_mutation = false) {
    AppliedTransaction result;
    result.command_accepted = false;
    result.command_error = error;
    result.rejected_before_mutation = before_mutation;
    return result;
}

DeterministicRecordKind input_kind(const CoreEventPayload& event) {
    constexpr DeterministicRecordKind kinds[]{
        DeterministicRecordKind::ParentSubmit, DeterministicRecordKind::ParentCancel,
        DeterministicRecordKind::ParentReplace, DeterministicRecordKind::CandidateTablePublished,
        DeterministicRecordKind::RuntimeViewPublished, DeterministicRecordKind::OrderEntrySessionChanged,
        DeterministicRecordKind::DispatchStarted, DeterministicRecordKind::DispatchResult,
        DeterministicRecordKind::ExecutionReportObserved, DeterministicRecordKind::ExecutionOutcome,
        DeterministicRecordKind::KillSwitchChanged, DeterministicRecordKind::RoutingGateChanged,
        DeterministicRecordKind::ReconciliationOutcome};
    static_assert(std::size(kinds) == std::variant_size_v<CoreEventPayload>);
    return kinds[event.index()];
}

ParentReportKind report_kind(const LiveParent& p) {
    switch (p.state) {
    case ParentState::Filled: return ParentReportKind::Filled;
    case ParentState::Canceled: return ParentReportKind::Canceled;
    case ParentState::Rejected: return ParentReportKind::Rejected;
    case ParentState::Suspended: return ParentReportKind::Suspended;
    case ParentState::CancelPending: return ParentReportKind::CancelPending;
    case ParentState::ReplacePending: return ParentReportKind::ReplacePending;
    default: return p.filled ? ParentReportKind::PartiallyFilled : ParentReportKind::RoutePlanned;
    }
}

static_assert(std::is_trivially_copyable_v<CandidateRuntimeView>);
static_assert(std::is_trivially_copyable_v<dataplane::BookSlotView>);

struct InstrumentControl {
    std::vector<CandidateRuntimeView> publications;
    std::vector<BookSlotView> views;
    std::vector<std::uint8_t> session_intervened;

    bool touched{};
    std::vector<CandidateRuntimeView> saved_publications;
    std::vector<BookSlotView> saved_views;
    std::vector<std::uint8_t> saved_session_intervened;
};

using Bytes = std::vector<std::byte>;

void append_u64(Bytes& bytes, std::uint64_t value) {
    const auto offset = bytes.size();
    bytes.resize(offset + sizeof(value));
    support::put_be64(bytes.data() + offset, value);
}

std::uint64_t take_u64(std::span<const std::byte>& input) {
    if (input.size() < sizeof(std::uint64_t)) throw std::invalid_argument("truncated forwarding state");
    const auto value = support::get_be64(input.data());
    input = input.subspan(sizeof(value));
    return value;
}

} // namespace

struct EmbeddedForwarder::Impl {
    std::shared_ptr<const CandidateTable> candidates;
    std::shared_ptr<const WireIdentityFactory> factory;
    std::map<VenueId, VenueConnection> connections;
    std::map<InstrumentId, InstrumentControl> control;
    std::unique_ptr<RouteKernel> kernel;
    std::uint64_t sequence{};
    std::uint64_t last_dispatch{};
    std::uint64_t last_observation_time_ns{};
    mutable std::vector<std::byte> control_image;
    mutable std::vector<CoreEvent> control_events_scratch;
    mutable bool control_changed{true};

    struct SavedVenueState final {
        VenueId venue{};
        std::uint64_t epoch{1U};
        OrderEntryState state{OrderEntryState::Disconnected};
        bool published{};
        std::uint64_t credit_generation{1U};
        std::uint32_t normal_credits{};
        std::uint32_t cancel_credits{};
    };
    bool transition_active{};
    bool transition_control_mutated{};
    std::uint64_t saved_sequence{};
    std::uint64_t saved_last_dispatch{};
    std::uint64_t saved_last_observation_time_ns{};
    std::shared_ptr<const CandidateTable> saved_candidates;
    std::vector<SavedVenueState> saved_venues;
    std::vector<InstrumentControl*> dirty_controls;

    void touch_instrument_control(InstrumentControl& inst) noexcept {
        if (!transition_active || inst.touched) return;
        inst.saved_publications.assign(
            inst.publications.begin(), inst.publications.end());
        inst.saved_views.assign(inst.views.begin(), inst.views.end());
        inst.saved_session_intervened.assign(
            inst.session_intervened.begin(), inst.session_intervened.end());
        inst.touched = true;
        dirty_controls.push_back(&inst);
    }

    void clear_dirty_controls() noexcept {
        for (InstrumentControl* inst : dirty_controls) {
            inst->touched = false;
        }
        dirty_controls.clear();
    }

    // The input, a route decision, two records per child, and the optional
    // release/canonicalization pair cover even a trade which triggers replacement.
    static constexpr std::size_t effect_capacity = kMaximumCandidatesPerInstrument + 1U;
    std::array<DeterministicRecord, 2U * kMaximumCandidatesPerInstrument + 4U> audit;
    std::array<CoreEffect, effect_capacity> outbound;
    std::array<CoreEffect, effect_capacity> other_kind;
    ParentReport parent_report;
    std::size_t audit_count{};
    std::size_t outbound_count{};
    bool has_report{};
    std::size_t maximum_input_bytes{};

    Bytes& record(DeterministicRecordKind kind) {
        auto& next = audit.at(audit_count++);
        next.kind = kind;
        next.payload.clear();
        return next.payload;
    }

    template<typename Effect>
    auto& next_intent() {
        const auto i = outbound_count++;
        auto& next = outbound.at(i);
        if (!std::holds_alternative<Effect>(next)) next.swap(other_kind[i]);
        return std::get<Effect>(next).intent;
    }

    void report(const LiveParent& p) {
        parent_report = {p.original.id, report_kind(p), p.state, p.filled, p.remainder, {}};
        has_report = true;
    }

    Impl(const CoreConfiguration& config, std::shared_ptr<const CandidateTable> fib,
         std::shared_ptr<const WireIdentityFactory> identities)
        : candidates(std::move(fib)), factory(std::move(identities)) {
        if (!candidates || !factory) throw std::invalid_argument("missing forwarding configuration");
        std::vector<WireIdentityPlannerBinding> bindings;
        for (const auto& profile : factory->profiles()) {
            VenueConnection connector;
            connector.profile = &profile;
            connector.factory = factory.get();
            if (!profile.venue || !profile.profile ||
                !connections.emplace(profile.venue, std::move(connector)).second)
                throw std::invalid_argument("invalid forwarding profile binding");
            bindings.push_back({profile.venue, profile.venue.value(), 1, plan_new, &connections.at(profile.venue), plan_cancel});
        }
        for (const auto& entry : candidates->entries()) {
            auto& instrument = control[entry.instrument];
            instrument.views.reserve(entry.candidates.size());
            instrument.publications.reserve(entry.candidates.size());
            instrument.session_intervened.reserve(entry.candidates.size());
            instrument.saved_views.reserve(entry.candidates.size());
            instrument.saved_publications.reserve(entry.candidates.size());
            instrument.saved_session_intervened.reserve(entry.candidates.size());
            for (const auto& route : entry.candidates) {
                if (!connections.contains(route.venue))
                    throw std::invalid_argument("route has no order-entry binding");
                connections.at(route.venue).symbols.emplace(entry.instrument, route.wire_symbol);
            }
        }
        maximum_input_bytes = config.capacities.audit_payload_bytes;
        if (!maximum_input_bytes || maximum_input_bytes > KernelCapacities::maximum_audit_payload_bytes)
            throw std::invalid_argument("invalid forwarding audit payload capacity");
        std::size_t fib_payload_bytes = 0U;
        if (CoreEventTranscriptCodec::encode_payload_into(
                CoreEvent{1U, CandidateTablePublishedEvent{candidates}, 0U},
                audit.front().payload,
                std::numeric_limits<std::size_t>::max())) {
            fib_payload_bytes = audit.front().payload.size();
        }
        audit.front().payload.clear();
        audit.front().payload.reserve(
            std::max({maximum_input_bytes, std::size_t{2048U}, fib_payload_bytes + 64U}));
        for (std::size_t i = 1; i < audit.size(); ++i)
            audit[i].payload.reserve(40U + adapters::kMaximumWireOrderIdLength);
        std::size_t longest_symbol{};
        for (const auto& entry : candidates->entries())
            for (const auto& route : entry.candidates)
                longest_symbol = std::max(longest_symbol, route.wire_symbol.size());
        for (std::size_t i = 0; i < outbound.size(); ++i) {
            auto& send = std::get<DispatchNewEffect>(outbound[i]).intent;
            auto& cancel = other_kind[i].emplace<DispatchCancelEffect>().intent;
            send.wire_order_id.reserve(adapters::kMaximumWireOrderIdLength);
            send.wire_symbol.reserve(longest_symbol);
            cancel.original_wire_order_id.reserve(adapters::kMaximumWireOrderIdLength);
            cancel.cancel_wire_order_id.reserve(adapters::kMaximumWireOrderIdLength);
            cancel.wire_symbol.reserve(longest_symbol);
        }
        std::size_t total_control_events = connections.size();
        for (const auto& entry : candidates->entries()) {
            total_control_events += entry.candidates.size();
        }
        control_events_scratch.reserve(total_control_events);
        control_image.reserve(control_state_size_bound());
        saved_venues.reserve(connections.size());
        dirty_controls.reserve(control.size());
        kernel = std::make_unique<RouteKernel>(config, *candidates, WireIdentityMode::RequireRegistered, bindings);
    }

    const CandidateHandle* configured(InstrumentId instrument, VenueId venue) const {
        const auto* set = candidates->find(instrument);
        if (!set) return nullptr;
        for (const auto& item : set->candidates) if (item.venue == venue) return &item;
        return nullptr;
    }

    std::span<const BookSlotView> views(InstrumentId instrument) const {
        const auto found = control.find(instrument);
        if (found == control.end()) return {};
        return found->second.views;
    }

    [[nodiscard]] static bool has_finite_quote_age(
        const std::span<const BookSlotView> books) noexcept {
        for (const auto& view : books) {
            if (view.maximum_quote_age_ns !=
                std::numeric_limits<std::uint64_t>::max()) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static std::uint64_t unbounded_publication_floor(
        const std::span<const BookSlotView> books) noexcept {
        std::uint64_t t{1U};
        for (const auto& view : books) {
            t = std::max(t, view.monotonic_publication_time_ns);
        }
        return t;
    }

    [[nodiscard]] std::uint64_t event_observation_time(
        const std::span<const BookSlotView> books,
        const std::uint64_t event_time_ns) const noexcept {
        if (event_time_ns != 0U) {
            return event_time_ns;
        }
        if (has_finite_quote_age(books)) {
            return 0U;
        }
        return std::max(last_observation_time_ns, unbounded_publication_floor(books));
    }

    [[nodiscard]] std::uint64_t inspection_observation_time(
        const std::span<const BookSlotView> books,
        const std::uint64_t explicit_time_ns) const noexcept {
        if (explicit_time_ns != 0U) {
            return explicit_time_ns;
        }
        if (last_observation_time_ns != 0U) {
            return last_observation_time_ns;
        }
        if (has_finite_quote_age(books)) {
            return 0U;
        }
        return unbounded_publication_floor(books);
    }

    AppliedTransaction publish(const RuntimeViewPublishedEvent& event) {
        auto view = event.view;
        const auto session = connections.find(view.venue);
        const auto inst = control.find(event.instrument);
        if (session == connections.end() || inst == control.end() ||
            !configured(event.instrument, view.venue) || !view.adjacency_generation) return rejected();
        view.order_entry_state = session->second.state;
        const auto cap = std::numeric_limits<std::uint32_t>::max();
        auto& current = inst->second;
        for (std::size_t i = 0; i < current.views.size(); ++i) {
            const auto& prev = current.publications[i];
            if (prev.venue != view.venue) continue;
            const bool intervened = current.session_intervened[i] != 0U;
            const bool stale_publisher = intervened
                ? (view.adjacency_generation <= prev.adjacency_generation)
                : (view.adjacency_generation < prev.adjacency_generation);
            if (stale_publisher ||
                (view.book && prev.book && view.book->version() < prev.book->version())) return rejected();
            const bool advance_slot =
                intervened || view.adjacency_generation > prev.adjacency_generation;
            if (advance_slot &&
                current.views[i].adjacency_generation == std::numeric_limits<std::uint64_t>::max()) {
                return rejected();
            }
            const std::uint64_t slot_gen = advance_slot
                ? std::max(current.views[i].adjacency_generation + 1U, view.adjacency_generation)
                : std::max(current.views[i].adjacency_generation, view.adjacency_generation);
            auto slot = make_book_slot_view(
                event.instrument, view, view.maximum_quote_age_ns, slot_gen,
                view.feed_sufficiently_fresh && view.book.has_value(),
                session->second.credit_generation, session->second.normal_credits,
                session->second.cancel_credits, slot_gen, cap);
            if (!slot.valid()) return rejected();
            touch_instrument_control(current);
            control_changed = true;
            transition_control_mutated = transition_active;
            current.views[i] = slot;
            current.publications[i] = std::move(view);
            current.session_intervened[i] = 0U;
            return {};
        }
        auto slot = make_book_slot_view(event.instrument, view, view.maximum_quote_age_ns,
            view.adjacency_generation, view.feed_sufficiently_fresh && view.book.has_value(),
            session->second.credit_generation, session->second.normal_credits, session->second.cancel_credits,
            view.adjacency_generation, cap);
        if (!slot.valid()) return rejected();
        touch_instrument_control(current);
        control_changed = true;
        transition_control_mutated = transition_active;
        current.publications.push_back(std::move(view));
        current.views.push_back(slot);
        current.session_intervened.push_back(0U);
        return {};
    }

    AppliedTransaction session(const OrderEntrySessionEvent& event) {
        auto found = connections.find(event.venue);
        if (found == connections.end() || !event.session_epoch || event.state > OrderEntryState::Degraded ||
            (found->second.published && event.session_epoch < found->second.epoch)) return rejected();
        for (const auto& [_, books] : control)
            for (const auto& view : books.views)
                if (view.venue == event.venue &&
                    view.adjacency_generation == std::numeric_limits<std::uint64_t>::max()) return rejected();
        if (!kernel->bind_session(event.venue, event.venue.value(), event.session_epoch)) return rejected();
        control_changed = true;
        transition_control_mutated = transition_active;
        found->second.published = true;
        found->second.epoch = event.session_epoch;
        found->second.state = event.state;
        for (auto& [instrument, books] : control) {
            static_cast<void>(instrument);
            for (std::size_t i = 0; i < books.views.size(); ++i) {
                if (books.views[i].venue == event.venue) {
                    touch_instrument_control(books);
                    ++books.views[i].adjacency_generation;
                    ++books.views[i].source_health_generation;
                    books.views[i].order_entry_state = event.state;
                    books.publications[i].order_entry_state = event.state;
                    books.session_intervened[i] = 1U;
                }
            }
        }
        return {};
    }

    void new_effect(const LiveChild& c, const ParentOrder& order) {
        auto& intent = next_intent<DispatchNewEffect>();
        intent.venue = c.venue;
        intent.parent = c.parent;
        intent.child = c.child;
        intent.instrument = order.instrument;
        intent.side = order.side;
        intent.quantity = intent.canonical_quantity = c.ordered;
        intent.limit_price = intent.canonical_limit_price = c.limit_price;
        intent.venue_quantity = c.venue_ordered;
        intent.venue_limit_price = c.venue_limit_price;
        intent.time_in_force = order.intent == RoutingIntent::AggressiveIOC ?
            adapters::TimeInForce::ImmediateOrCancel : adapters::TimeInForce::GoodTillCancel;
        intent.parent_revision = c.parent_revision;
        intent.session_epoch = c.venue_session_epoch;
        intent.wire_order_id = wire_string(c.wire_identity);
        intent.wire_symbol = connections.at(c.venue).symbols.at(order.instrument);
    }

    AppliedTransaction submit(
        const ParentOrder& order,
        const std::uint64_t observed_at_ns,
        const bool replacement = false) {
        if (!replacement) {
            const auto existing = kernel->request_status(order);
            if (existing == RequestStatus::Conflict) return rejected(CommandError::ConflictingParentId, true);
            if (existing == RequestStatus::Replay) {
                AppliedTransaction result;
                result.idempotent_replay = true;
                return result;
            }
        }
        const auto books = views(order.instrument);
        const auto timestamp = event_observation_time(books, observed_at_ns);
        const auto planned = kernel->plan(order, books, timestamp);
        if (!planned.accepted()) {
            if (planned.execution_capacity_exceeded) kernel->record_execution_capacity_refusal();
            if (replacement && planned.status != PlanStatus::CapacityExceeded)
                kernel->replacement_rejected(order.id);
            if (planned.status == PlanStatus::RouteRejected && planned.hard_error == CommandError::None) {
                if (!replacement) {
                    return transition(
                        kernel->reject_parent(order, planned.plan.remainder_reason),
                        VenueId{},
                        observed_at_ns);
                }
                AppliedTransaction result;
                const auto rejected_parent = kernel->parent(order.id);
                if (!rejected_parent) throw std::logic_error("rejected replacement parent absent from forwarding owner");
                report(*rejected_parent);
                return result;
            }
            auto error = planned.hard_error;
            if (error == CommandError::None)
                error = planned.status == PlanStatus::CapacityExceeded ? CommandError::IngressSaturated
                                                                      : CommandError::InvalidCommand;
            return rejected(error, !replacement);
        }
        const auto& plan = planned.plan;
        if (!kernel->commit(plan, books, timestamp).committed()) return rejected(CommandError::IngressSaturated);
        AppliedTransaction result;
        auto& decision = record(DeterministicRecordKind::RouteDecision);
        append_u64(decision, order.id.value());
        append_u64(decision, plan.candidate_table_generation);
        append_u64(decision, plan.allocated.units);
        append_u64(decision, plan.remainder.units);
        for (std::size_t i = 0; i < plan.allocation_count; ++i) {
            const auto& a = plan.allocations[i];
            const auto& child = plan.planned_children[i];
            const auto live = kernel->child(child.child_order_id);
            if (!live) throw std::logic_error("committed child absent from forwarding owner");
            auto& reservation = record(DeterministicRecordKind::RiskReservationCreated);
            append_u64(reservation, order.id.value());
            append_u64(reservation, live->child.value());
            append_u64(reservation, a.venue.value());
            append_u64(reservation, a.quantity.units);
            auto& prepared = record(DeterministicRecordKind::ChildPrepared);
            prepared.assign(reservation.begin(), reservation.end());
            append_u64(prepared, live->venue_session_epoch);
            prepared.insert(prepared.end(), live->wire_identity.value().begin(), live->wire_identity.value().end());
            new_effect(*live, order);
        }
        const auto committed_parent = kernel->parent(order.id);
        if (!committed_parent) throw std::logic_error("committed parent absent from forwarding owner");
        report(*committed_parent);
        return result;
    }

    bool release_saved_replacement(
        const ParentOrder& order,
        const std::uint64_t observed_at_ns) {
        const auto books = views(order.instrument);
        const auto timestamp = event_observation_time(books, observed_at_ns);
        const auto planned = kernel->plan(order, books, timestamp);
        if (!planned.accepted()) {
            if (planned.execution_capacity_exceeded) kernel->record_execution_capacity_refusal();
            if (planned.status == PlanStatus::CapacityExceeded) return false;
            kernel->replacement_rejected(order.id);
            const auto parent = kernel->parent(order.id);
            if (!parent) throw std::logic_error("saved replacement parent absent from forwarding owner");
            report(*parent);
            return true;
        }
        const auto& plan = planned.plan;
        if (outbound_count + plan.allocation_count > outbound.size() ||
            audit_count + 1U + 2U * plan.allocation_count > audit.size()) {
            return false;
        }
        if (!kernel->commit(plan, books, timestamp).committed()) {
            return false;
        }
        auto& decision = record(DeterministicRecordKind::RouteDecision);
        append_u64(decision, order.id.value());
        append_u64(decision, plan.candidate_table_generation);
        append_u64(decision, plan.allocated.units);
        append_u64(decision, plan.remainder.units);
        for (std::size_t i = 0; i < plan.allocation_count; ++i) {
            const auto& a = plan.allocations[i];
            const auto& child = plan.planned_children[i];
            const auto live = kernel->child(child.child_order_id);
            if (!live) throw std::logic_error("committed replacement child absent from forwarding owner");
            auto& reservation = record(DeterministicRecordKind::RiskReservationCreated);
            append_u64(reservation, order.id.value());
            append_u64(reservation, live->child.value());
            append_u64(reservation, a.venue.value());
            append_u64(reservation, a.quantity.units);
            auto& prepared = record(DeterministicRecordKind::ChildPrepared);
            prepared.assign(reservation.begin(), reservation.end());
            append_u64(prepared, live->venue_session_epoch);
            prepared.insert(prepared.end(), live->wire_identity.value().begin(), live->wire_identity.value().end());
            new_effect(*live, order);
        }
        const auto committed_parent = kernel->parent(order.id);
        if (!committed_parent) throw std::logic_error("committed replacement parent absent from forwarding owner");
        report(*committed_parent);
        return true;
    }

    AppliedTransaction execution(
        const adapters::NormalizedExecutionReport& event,
        const std::uint64_t observed_at_ns) {
        const auto applied = kernel->execution(event);
        if (applied.status == LiveStatus::CapacityExceeded) {
            // The execution-id table is full. The kernel suspended the child with
            // all exposure reserved. Commit this observation and suspension together.
            const auto suspended = kernel->parent(applied.parent);
            if (!suspended) throw std::logic_error("suspended parent absent from forwarding owner");
            report(*suspended);
            return {};
        }
        auto result = transition(applied, event.venue, observed_at_ns);
        if (applied.canonicalized) {
            auto& delta = record(DeterministicRecordKind::ExecutionCanonicalized);
            append_u64(delta, applied.parent.value());
            append_u64(delta, event.venue.value());
            append_u64(delta, applied.fill_delta.units);
        }
        return result;
    }

    AppliedTransaction transition(
        const LiveResult& next,
        const VenueId venue = VenueId{},
        const std::uint64_t observed_at_ns = 0U) {
        auto result = effects(next, observed_at_ns);
        if (result.command_accepted && next.risk_released) {
            auto& release = record(DeterministicRecordKind::RiskReservationReleased);
            append_u64(release, next.parent.value());
            append_u64(release, venue.value());
            append_u64(release, next.risk_released.units);
        }
        return result;
    }

    AppliedTransaction effects(
        const LiveResult& next,
        const std::uint64_t observed_at_ns) {
        if (next.status == LiveStatus::Rejected) return rejected(next.error);
        if (next.status == LiveStatus::CapacityExceeded) return rejected(CommandError::IngressSaturated);
        AppliedTransaction result;
        if (next.status == LiveStatus::Ignored || next.status == LiveStatus::Duplicate) return result;
        if (next.replacement) {
            if (kernel->recovery_only() || !kernel->routing_enabled()) {
                const auto held_parent = kernel->parent(next.parent);
                if (!held_parent) throw std::logic_error("held replacement parent absent from forwarding owner");
                report(*held_parent);
                return result;
            }
            result = submit(*next.replacement, observed_at_ns, true);
            if (result.command_accepted) return result;
            // Terminal ownership of the old children is established. If the new
            // revision hits transient saturation, preserve capacity backpressure;
            // otherwise mark the replacement rejected.
            if (result.command_error == CommandError::IngressSaturated) return result;
            kernel->replacement_rejected(next.parent);
            result = {};
            const auto rejected_parent = kernel->parent(next.parent);
            if (!rejected_parent) throw std::logic_error("rejected replacement parent absent from forwarding owner");
            report(*rejected_parent);
            return result;
        }
        const auto parent = kernel->parent(next.parent);
        if (!parent) return result;
        if (next.retry_new) {
            const auto retry_child = kernel->child(*next.retry_new);
            if (!retry_child) throw std::logic_error("retry target missing from forwarding owner");
            new_effect(*retry_child, parent->original);
        }
        for (std::size_t i = 0; i < next.cancel_count; ++i) {
            const auto c = kernel->child(next.cancel_children[i]);
            if (!c) throw std::logic_error("cancel target missing from forwarding owner");
            const auto& venue = connections.at(c->venue);
            InlineWireIdentity cancel = c->cancel_wire;
            if (!cancel.size) {
                if (c->cancel_attempt_ordinal == std::numeric_limits<std::uint64_t>::max()) {
                    return rejected();
                }
                const WireIdentityPlanRequest request{
                    c->venue, c->child, 0, c->venue_session_id,
                    c->venue_session_epoch, c->parent, c->parent_revision,
                    &venue, c->cancel_attempt_ordinal + 1U};
                if (wire_id(request, cancel, DispatchAttemptKind::Cancel) != WireIdentityPlanStatus::Planned ||
                    !kernel->set_cancel_wire(c->child, cancel)) return rejected();
            }
            auto& intent = next_intent<DispatchCancelEffect>();
            intent.venue = c->venue;
            intent.parent = c->parent;
            intent.child = c->child;
            intent.side = parent->original.side;
            intent.original_quantity = intent.canonical_original_quantity = c->ordered;
            intent.venue_original_quantity = c->venue_ordered;
            intent.session_epoch = c->venue_session_epoch;
            intent.original_wire_order_id = wire_string(c->wire_identity);
            intent.cancel_wire_order_id = wire_string(cancel);
            intent.wire_symbol = venue.symbols.at(parent->original.instrument);
        }
        report(*parent);
        return result;
    }

    AppliedTransaction start_dispatch(const DispatchStartedEvent& event) {
        const auto c = kernel->child(event.child);
        if (!c || c->venue != event.venue || c->venue_session_epoch != event.session_epoch ||
            (event.kind != DispatchAttemptKind::New && event.kind != DispatchAttemptKind::Cancel))
            return rejected();
        const auto& identity = event.kind == DispatchAttemptKind::New ? c->wire_identity : c->cancel_wire;
        if (!identity.size || event.wire_order_id != wire_string(identity)) return rejected();
        const auto attempt = kernel->begin_dispatch(c->child, event.kind, c->cancel_wire, event.attempt_id);
        if (!attempt) return rejected();
        AppliedTransaction result;
        result.dispatch_attempt_id = attempt;
        last_dispatch = std::max(last_dispatch, attempt);
        return result;
    }

    AppliedTransaction apply(const CoreEvent& event, bool observe_rejections) {
        if (!event.ingress_sequence || event.ingress_sequence <= sequence) return rejected();
        if (last_observation_time_ns != 0U &&
            (event.observation_time_ns == 0U ||
             event.observation_time_ns < last_observation_time_ns)) {
            return rejected(CommandError::InvalidCommand, true);
        }
        audit_count = 1;
        outbound_count = 0;
        has_report = false;
        const bool management_image = std::holds_alternative<RuntimeViewPublishedEvent>(event.payload) ||
            std::holds_alternative<CandidateTablePublishedEvent>(event.payload);
        // Management images can exceed the normal order/acknowledgement scratch.
        const auto limit = management_image ? std::numeric_limits<std::size_t>::max() : maximum_input_bytes;
        try {
            if (!CoreEventTranscriptCodec::encode_payload_into(event, audit.front().payload, limit))
                return rejected(CommandError::IngressSaturated);
        } catch (const std::invalid_argument&) {
            return rejected();
        }
        auto result = std::visit([&](const auto& p) -> AppliedTransaction {
            using T = std::decay_t<decltype(p)>;
            if constexpr (std::is_same_v<T, ParentSubmitEvent>) return submit(p.order, event.observation_time_ns);
            else if constexpr (std::is_same_v<T, ParentReplaceEvent>) return transition(kernel->replace(p.replacement), VenueId{}, event.observation_time_ns);
            else if constexpr (std::is_same_v<T, ParentCancelEvent>) return transition(kernel->cancel(p.parent), VenueId{}, event.observation_time_ns);
            else if constexpr (std::is_same_v<T, ExecutionReportEvent>) return execution(p.report, event.observation_time_ns);
            else if constexpr (std::is_same_v<T, LocalDispatchEvent>) return transition(kernel->dispatch_result(p.result), p.result.venue, event.observation_time_ns);
            else if constexpr (std::is_same_v<T, DispatchStartedEvent>) return start_dispatch(p);
            else if constexpr (std::is_same_v<T, DispatchTimeoutEvent>) return transition(kernel->dispatch_timeout(p.child), VenueId{}, event.observation_time_ns);
            else if constexpr (std::is_same_v<T, ReconciliationEvent>) {
                const auto child = kernel->child(p.child);
                return transition(kernel->reconcile(p), child ? child->venue : VenueId{}, event.observation_time_ns);
            }
            else if constexpr (std::is_same_v<T, RuntimeViewPublishedEvent>) return publish(p);
            else if constexpr (std::is_same_v<T, OrderEntrySessionEvent>) return session(p);
            else if constexpr (std::is_same_v<T, CandidateTablePublishedEvent>) {
                if (!p.table || !kernel->publish_candidates(*p.table)) return rejected();
                candidates = p.table;
                return {};
            } else if constexpr (std::is_same_v<T, KillSwitchEvent>) {
                static_cast<void>(kernel->set_kill_switch(p.active));
                return {};
            } else {
                static_assert(std::is_same_v<T, RoutingGateEvent>);
                const bool was_recovery_only = kernel->recovery_only();
                if (p.enabled && was_recovery_only && !kernel->complete_recovery())
                    return rejected(CommandError::RecoveryInProgress);
                static_cast<void>(kernel->set_routing_enabled(p.enabled));
                if (p.enabled && was_recovery_only) {
                    std::array<ParentOrder, kMaximumActiveParents> saved{};
                    const std::size_t saved_count = kernel->pending_replacements(saved);
                    if (saved_count > saved.size()) return rejected(CommandError::IngressSaturated);
                    for (std::size_t i = 0; i < saved_count; ++i) {
                        if (!release_saved_replacement(saved[i], event.observation_time_ns)) {
                            return rejected(CommandError::IngressSaturated);
                        }
                    }
                }
                return {};
            }
        }, event.payload);
        if (observe_rejections || !result.rejected_before_mutation) {
            sequence = event.ingress_sequence;
            if (event.observation_time_ns != 0U) {
                last_observation_time_ns = event.observation_time_ns;
            }
        }
        if (result.command_accepted) {
            audit.front().kind = input_kind(event.payload);
            for (std::size_t i = 0; i < audit_count; ++i) audit[i].ingress_sequence = sequence;
            result.records = std::span{audit}.first(audit_count);
            result.effects = std::span{outbound}.first(outbound_count);
            if (has_report) result.reports = {&parent_report, 1};

        }
        return result;
    }

    RouteTrace trace(
        const ParentOrder& order,
        const std::uint64_t observed_at_ns = 0U) const {
        const auto books = views(order.instrument);
        const auto result = kernel->plan(
            order, books, inspection_observation_time(books, observed_at_ns));
        const auto& plan = result.plan;
        RouteTrace trace;
        trace.hard_rejection = result.hard_error;
        trace.hard_risk_accepted = result.hard_error == CommandError::None;
        trace.risk_generation = kernel->risk_generation();
        auto& d = trace.decision;
        d.risk_generation = trace.risk_generation;
        d.candidate_table_generation = plan.candidate_table_generation;
        d.allocated = plan.allocated;
        d.remainder = plan.remainder;
        d.remainder_reason = plan.remainder_reason;
        d.reject_reason = plan.reject_reason;
        d.observed_truncated_depth = plan.observed_truncated_depth;
        if (!result.accepted() && d.reject_reason == RouteRejectReason::None)
            d.reject_reason = RouteRejectReason::InvalidParent;
        for (const auto& p : plan.pins()) d.candidate_pins.push_back(p.market);
        d.allocations.assign(plan.child_allocations().begin(), plan.child_allocations().end());
        d.exclusions.assign(plan.candidate_exclusions().begin(), plan.candidate_exclusions().end());
        return trace;
    }

    SorSnapshot snapshot() const {
        auto out = kernel->inspect();
        out.last_ingress_sequence = sequence;
        out.last_dispatch_attempt_id = last_dispatch;
        for (auto& child : out.children) child.wire_profile = *connections.at(child.venue).profile;
        return out;
    }

    void refresh_control_image() const {
        if (!control_changed) return;
        control_events_scratch.clear();
        for (const auto& [id, c] : connections)
            if (c.published) control_events_scratch.push_back({control_events_scratch.size() + 1U, OrderEntrySessionEvent{id, c.epoch, c.state}});
        for (const auto& [id, books] : control)
            for (const auto& view : books.publications)
                control_events_scratch.push_back({control_events_scratch.size() + 1U, RuntimeViewPublishedEvent{id, view}});
        CoreEventTranscriptCodec::encode_into(control_events_scratch, control_image);
        control_changed = false;
    }

    std::size_t control_state_size_bound() const {
        std::size_t control_bound = 1024 + connections.size() * 256 + control.size() * 32;
        for (const auto& entry : candidates->entries())
            control_bound += entry.candidates.size() * (sizeof(BookSlotView) + 592);
        return control_bound;
    }

    std::size_t maximum_saved_state_size() const {
        return control_state_size_bound() + kernel->maximum_saved_state_size();
    }

    std::size_t maximum_active_head_size() const {
        return control_state_size_bound() + (20U + connections.size() * 9U) * sizeof(std::uint64_t);
    }

    void write_forwarder_prefix_into(Bytes& image) const {
        refresh_control_image();
        append_u64(image, 0x335244574653ULL);
        append_u64(image, sequence);
        append_u64(image, last_dispatch);
        append_u64(image, last_observation_time_ns);
        append_u64(image, connections.size());
        for (const auto& [id, c] : connections) {
            append_u64(image, id.value());
            append_u64(image, c.credit_generation);
            append_u64(image, c.normal_credits);
            append_u64(image, c.cancel_credits);
        }
        append_u64(image, control_image.size());
        image.insert(image.end(), control_image.begin(), control_image.end());
        append_u64(image, control.size());
        for (const auto& [inst_id, books] : control) {
            append_u64(image, inst_id.value());
            append_u64(image, books.views.size());
            for (std::size_t i = 0; i < books.views.size(); ++i) {
                append_u64(image, books.views[i].venue.value());
                append_u64(image, books.views[i].adjacency_generation);
                append_u64(image, books.session_intervened[i] != 0U ? 1U : 0U);
            }
        }
    }

    void save_active_head_into(Bytes& image) const {
        write_forwarder_prefix_into(image);
        kernel->save_active_header_into(image);
    }

    void save_state_into(Bytes& image) const {
        write_forwarder_prefix_into(image);
        kernel->save_state_into(image);
    }

    void begin_transition() noexcept {
        clear_dirty_controls();
        transition_control_mutated = false;
        saved_sequence = sequence;
        saved_last_dispatch = last_dispatch;
        saved_last_observation_time_ns = last_observation_time_ns;
        saved_candidates = candidates;
        saved_venues.clear();
        for (const auto& [id, c] : connections) {
            saved_venues.push_back(SavedVenueState{
                id,
                c.epoch,
                c.state,
                c.published,
                c.credit_generation,
                c.normal_credits,
                c.cancel_credits});
        }
        kernel->begin_transition();
        transition_active = true;
    }

    void commit_transition() noexcept {
        transition_active = false;
        transition_control_mutated = false;
        saved_candidates.reset();
        clear_dirty_controls();
        kernel->commit_transition();
    }

    void rollback_transition() noexcept {
        if (!transition_active) return;
        transition_active = false;
        sequence = saved_sequence;
        last_dispatch = saved_last_dispatch;
        last_observation_time_ns = saved_last_observation_time_ns;
        if (saved_candidates) {
            candidates = std::move(saved_candidates);
        }
        for (InstrumentControl* inst : dirty_controls) {
            inst->publications.assign(
                inst->saved_publications.begin(), inst->saved_publications.end());
            inst->views.assign(inst->saved_views.begin(), inst->saved_views.end());
            inst->session_intervened.assign(
                inst->saved_session_intervened.begin(),
                inst->saved_session_intervened.end());
            inst->touched = false;
        }
        dirty_controls.clear();
        for (const auto& saved : saved_venues) {
            auto& c = connections.at(saved.venue);
            c.epoch = saved.epoch;
            c.state = saved.state;
            c.published = saved.published;
            c.credit_generation = saved.credit_generation;
            c.normal_credits = saved.normal_credits;
            c.cancel_credits = saved.cancel_credits;
            for (auto& [_, instrument] : control) {
                for (auto& slot : instrument.views) {
                    if (slot.venue != saved.venue) continue;
                    slot.tx_credit_generation = saved.credit_generation;
                    slot.normal_tx_credits = saved.normal_credits;
                    slot.cancel_reserved_tx_credits = saved.cancel_credits;
                }
            }
        }
        if (transition_control_mutated) {
            control_changed = true;
            transition_control_mutated = false;
        }
        kernel->rollback_transition();
    }

    void restore_state(std::span<const std::byte> bytes, bool forwarding_only = false) {
        if (!forwarding_only) control_changed = true;
        if (take_u64(bytes) != 0x335244574653ULL) throw std::invalid_argument("invalid forwarding checkpoint");
        auto restored_sequence = take_u64(bytes);
        auto restored_dispatch = take_u64(bytes);
        auto restored_observation_time_ns = take_u64(bytes);
        if (take_u64(bytes) != connections.size()) throw std::invalid_argument("changed venue bindings");
        for (auto& [id, c] : connections) {
            if (take_u64(bytes) != id.value()) throw std::invalid_argument("changed venue binding");
            auto generation = take_u64(bytes);
            auto normal = take_u64(bytes);
            auto cancel = take_u64(bytes);
            if (!generation || std::max(normal, cancel) > std::numeric_limits<std::uint32_t>::max())
                throw std::invalid_argument("invalid restored egress credits");
            c.credit_generation = generation;
            c.normal_credits = static_cast<std::uint32_t>(normal);
            c.cancel_credits = static_cast<std::uint32_t>(cancel);
            if (forwarding_only) {
                for (auto& [_, instrument] : control) {
                    for (auto& view : instrument.views) {
                        if (view.venue != id) continue;
                        view.tx_credit_generation = generation;
                        view.normal_tx_credits = c.normal_credits;
                        view.cancel_reserved_tx_credits = c.cancel_credits;
                    }
                }
            }
        }
        auto length = take_u64(bytes);
        if (length > bytes.size()) throw std::invalid_argument("invalid forwarding control image");
        const auto control_payload = bytes.first(static_cast<std::size_t>(length));
        bytes = bytes.subspan(static_cast<std::size_t>(length));
        if (forwarding_only) {
            if (take_u64(bytes) != control.size())
                throw std::invalid_argument("changed instrument control bindings");
            for (const auto& [expected_inst, _] : control) {
                if (take_u64(bytes) != expected_inst.value())
                    throw std::invalid_argument("changed instrument control id");
                const auto slot_count = take_u64(bytes);
                if (slot_count > kMaximumCandidatesPerInstrument)
                    throw std::invalid_argument("invalid restored slot count");
                for (std::size_t i = 0; i < slot_count; ++i) {
                    const VenueId venue{static_cast<std::uint32_t>(take_u64(bytes))};
                    const auto slot_gen = take_u64(bytes);
                    const auto intervened = take_u64(bytes);
                    if (!venue || !slot_gen || intervened > 1U)
                        throw std::invalid_argument("invalid restored slot pin");
                }
            }
            kernel->restore_committed_state(bytes);
            sequence = restored_sequence;
            last_dispatch = restored_dispatch;
            last_observation_time_ns = restored_observation_time_ns;
            return;
        }
        auto events = CoreEventTranscriptCodec::decode(control_payload);
        for (auto& [_, instrument] : control) {
            instrument.views.clear();
            instrument.publications.clear();
            instrument.session_intervened.clear();
        }
        for (auto& [_, c] : connections) { c.published = false; c.epoch = 1; c.state = OrderEntryState::Disconnected; }
        for (const auto& e : events) {
            AppliedTransaction restored;
            if (auto* s = std::get_if<OrderEntrySessionEvent>(&e.payload)) restored = session(*s);
            else if (auto* v = std::get_if<RuntimeViewPublishedEvent>(&e.payload)) restored = publish(*v);
            else throw std::invalid_argument("unexpected forwarding control record");
            if (!restored.command_accepted) throw std::invalid_argument("invalid forwarding control record");
        }
        if (take_u64(bytes) != control.size()) throw std::invalid_argument("changed instrument control bindings");
        for (auto& [inst_id, books] : control) {
            if (take_u64(bytes) != inst_id.value())
                throw std::invalid_argument("changed instrument control id");
            if (take_u64(bytes) != books.views.size())
                throw std::invalid_argument("restored slot count mismatch");
            for (std::size_t i = 0; i < books.views.size(); ++i) {
                const VenueId venue{static_cast<std::uint32_t>(take_u64(bytes))};
                const auto slot_gen = take_u64(bytes);
                const auto intervened = take_u64(bytes);
                if (venue != books.views[i].venue ||
                    slot_gen < books.publications[i].adjacency_generation ||
                    intervened > 1U) {
                    throw std::invalid_argument("restored slot pin mismatch");
                }
                books.views[i].adjacency_generation = slot_gen;
                books.views[i].source_health_generation = slot_gen;
                books.session_intervened[i] =
                    intervened != 0U ? std::uint8_t{1U} : std::uint8_t{0U};
            }
        }
        kernel->restore_state(bytes);
        sequence = restored_sequence;
        last_dispatch = restored_dispatch;
        last_observation_time_ns = restored_observation_time_ns;
    }

    void begin_recovery() {
        control_changed = true;
        last_observation_time_ns = 0U;
        kernel->resume_recovery();
        for (auto& [_, c] : connections) c.state = OrderEntryState::Disconnected;
        for (auto& [_, instrument] : control) {
            instrument.views.clear();
            instrument.publications.clear();
            instrument.session_intervened.clear();
        }
    }

    bool recovery_consistent(const std::uint64_t observed_at_ns = 0U) const {
        if (!kernel->execution_consistent()) return false;
        bool has_active_route = false;
        for (const auto& entry : candidates->entries()) {
            const auto books = views(entry.instrument);
            const auto timestamp = inspection_observation_time(books, observed_at_ns);
            for (const auto& c : entry.candidates) {
                if (c.admin_state == AdminState::Down) continue;
                has_active_route = true;
                if (timestamp == 0U) continue;
                const auto found = std::find_if(books.begin(), books.end(), [&](const BookSlotView& v) {
                    return v.venue == c.venue && v.order_entry_state == OrderEntryState::Ready &&
                           v.market_data_state == MarketDataState::Live && v.instrument_state == InstrumentState::Trading &&
                           v.fresh_at(timestamp);
                });
                if (found != books.end()) return true;
            }
        }
        return !has_active_route;
    }
};

EmbeddedForwarder::EmbeddedForwarder(
    CoreConfiguration configuration,
    std::shared_ptr<const CandidateTable> candidates)
    : impl_(std::make_unique<Impl>(
          std::move(configuration),
          candidates,
          std::make_shared<DirectCoreTestWireIdentityFactory>(
              candidates))) {}

EmbeddedForwarder::EmbeddedForwarder(
    CoreConfiguration configuration,
    std::shared_ptr<const CandidateTable> candidates,
    std::shared_ptr<const adapters::WireIdentityFactory>
        input_wire_identity_factory)
    : impl_(std::make_unique<Impl>(
          std::move(configuration),
          std::move(candidates),
          std::move(input_wire_identity_factory))) {}

EmbeddedForwarder::~EmbeddedForwarder() = default;
EmbeddedForwarder::EmbeddedForwarder(EmbeddedForwarder&&) noexcept = default;
EmbeddedForwarder& EmbeddedForwarder::operator=(EmbeddedForwarder&&) noexcept = default;

AppliedTransaction EmbeddedForwarder::apply_borrowed(const CoreEvent& event) {
    return impl_->apply(event, false);
}

ApplyResult EmbeddedForwarder::apply(const CoreEvent& event) {
    const auto view = impl_->apply(event, true);
    return {view.command_accepted, view.idempotent_replay, view.command_error,
        {view.records.begin(), view.records.end()}, {view.effects.begin(), view.effects.end()},
        {view.reports.begin(), view.reports.end()}, view.dispatch_attempt_id};
}

RouteTrace EmbeddedForwarder::trace(
    const ParentOrder& order,
    const std::uint64_t observed_at_ns) const {
    return impl_->trace(order, observed_at_ns);
}

SorSnapshot EmbeddedForwarder::snapshot() const {
    return impl_->snapshot();
}

ForwarderControlView EmbeddedForwarder::control_view(
    const std::uint64_t observed_at_ns) const {
    ForwarderControlView output;
    output.sessions.reserve(impl_->connections.size());
    for (const auto& [venue, connection] : impl_->connections) {
        output.sessions.push_back(ForwarderVenueSessionView{
            venue,
            connection.published,
            connection.epoch,
            connection.state,
        });
    }
    for (const auto& [instrument, inst_control] : impl_->control) {
        static_cast<void>(instrument);
        const std::uint64_t timestamp = impl_->inspection_observation_time(
            inst_control.views, observed_at_ns);
        for (std::size_t index = 0U; index < inst_control.views.size(); ++index) {
            const auto& slot = inst_control.views[index];
            const bool intervened = index < inst_control.session_intervened.size() &&
                                    inst_control.session_intervened[index] != 0U;
            const bool fresh = timestamp != 0U && slot.fresh_at(timestamp);
            output.slots.push_back(ForwarderAdjacencySlotView{
                slot,
                intervened,
                fresh,
            });
        }
    }
    return output;
}

std::uint64_t EmbeddedForwarder::last_observation_time_ns() const noexcept {
    return impl_->last_observation_time_ns;
}

std::vector<std::byte> EmbeddedForwarder::save_state() const {
    Bytes result;
    result.reserve(maximum_saved_state_size());
    save_state_into(result);
    return result;
}

void EmbeddedForwarder::save_state_into(Bytes& destination) const {
    impl_->save_state_into(destination);
}

std::size_t EmbeddedForwarder::maximum_saved_state_size() const {
    return impl_->maximum_saved_state_size();
}

std::size_t EmbeddedForwarder::maximum_active_head_size() const {
    return impl_->maximum_active_head_size();
}

void EmbeddedForwarder::save_active_head_into(Bytes& destination) const {
    impl_->save_active_head_into(destination);
}

std::size_t EmbeddedForwarder::completion_image_growth_bound() const noexcept {
    return impl_->kernel->completion_image_growth_bound();
}

void EmbeddedForwarder::restore_state(const std::span<const std::byte> state) {
    impl_->restore_state(state);
}

void EmbeddedForwarder::restore_committed_forwarding(std::span<const std::byte> state) {
    impl_->restore_state(state, true);
}

void EmbeddedForwarder::begin_transition() noexcept {
    impl_->begin_transition();
}

void EmbeddedForwarder::commit_transition() noexcept {
    impl_->commit_transition();
}

void EmbeddedForwarder::rollback_transition() noexcept {
    impl_->rollback_transition();
}

void EmbeddedForwarder::rollback_forwarding_transition() noexcept {
    impl_->rollback_transition();
}

const dataplane::RouteKernel& EmbeddedForwarder::route_kernel() const noexcept {
    return *impl_->kernel;
}

void EmbeddedForwarder::begin_recovery() {
    impl_->begin_recovery();
}

bool EmbeddedForwarder::recovery_consistent(
    const std::uint64_t observed_at_ns) const {
    return impl_->recovery_consistent(observed_at_ns);
}

bool EmbeddedForwarder::child_terminal(ChildOrderId id) const noexcept {
    const auto child = impl_->kernel->child(id);
    return child && (child->state == ChildState::Filled || child->state == ChildState::Canceled ||
                     child->state == ChildState::Rejected);
}

void EmbeddedForwarder::set_egress_credits(VenueId venue, std::uint32_t normal, std::uint32_t cancel) {
    auto& c = impl_->connections.at(venue);
    if (c.normal_credits == normal && c.cancel_credits == cancel) return;
    if (c.credit_generation == std::numeric_limits<std::uint64_t>::max())
        throw std::overflow_error("egress credit generation exhausted");
    ++c.credit_generation;
    c.normal_credits = normal;
    c.cancel_credits = cancel;
    for (auto& [instrument, books] : impl_->control) {
        static_cast<void>(instrument);
        for (auto& slot : books.views) {
            if (slot.venue != venue) continue;
            slot.tx_credit_generation = c.credit_generation;
            slot.normal_tx_credits = normal;
            slot.cancel_reserved_tx_credits = cancel;
        }
    }
}

}  // namespace sorx::detail
