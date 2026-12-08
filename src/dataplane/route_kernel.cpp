#include "sorx/dataplane/route_kernel.hpp"
#include "sorx/support/endian_io.hpp"
#include <bit>
#include <cstring>

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace sorx::dataplane {
namespace {

inline constexpr std::size_t kInstrumentMapCapacity = 512U;
inline constexpr std::size_t kVenueMapCapacity = 128U;
inline constexpr std::size_t kChildMapCapacity =
    kMaximumActiveParents * kMaximumCandidatesPerInstrument * 2U;
inline constexpr std::size_t kInvalidIndex =
    std::numeric_limits<std::size_t>::max();

[[nodiscard]] constexpr bool valid_side(const Side side) noexcept {
    return side == Side::Buy || side == Side::Sell;
}

[[nodiscard]] constexpr bool valid_intent(const RoutingIntent intent) noexcept {
    return intent == RoutingIntent::AggressiveIOC ||
           intent == RoutingIntent::PassiveGTC;
}

[[nodiscard]] constexpr std::uint64_t mix_id(std::uint64_t value) noexcept {
    value ^= value >> 30U;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27U;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
}

struct WireIdentityKey final {
    std::uint64_t raw{};

    [[nodiscard]] constexpr std::uint64_t value() const noexcept { return raw; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return raw != 0U;
    }
    constexpr auto operator<=>(const WireIdentityKey&) const noexcept = default;
};

[[nodiscard]] WireIdentityKey make_wire_identity_key(
    const VenueId venue,
    const std::uint64_t venue_session_id,
    const std::uint64_t venue_session_epoch,
    const InlineWireIdentity& identity) noexcept {
    std::uint64_t hash = 1469598103934665603ULL;
    const auto absorb = [&hash](const std::uint64_t value) noexcept {
        for (std::size_t byte{}; byte < sizeof(value); ++byte) {
            hash ^= (value >> (byte * 8U)) & 0xffU;
            hash *= 1099511628211ULL;
        }
    };
    absorb(venue.value());
    absorb(venue_session_id);
    absorb(venue_session_epoch);
    absorb(identity.size);
    for (const std::byte value : identity.value()) {
        hash ^= std::to_integer<std::uint8_t>(value);
        hash *= 1099511628211ULL;
    }
    return WireIdentityKey{hash == 0U ? 1U : hash};
}

template <typename Id, std::size_t DefaultCapacity>
class FixedIndexMap final {
public:
    explicit FixedIndexMap(std::size_t requested = DefaultCapacity)
        : Capacity(std::bit_ceil(std::max(std::size_t{2}, requested))), entries_(Capacity) {}
    void clear() noexcept { std::fill(entries_.begin(), entries_.end(), Entry{}); }

    [[nodiscard]] bool insert(const Id id, const std::size_t index) noexcept {
        std::size_t slot = static_cast<std::size_t>(mix_id(id.value())) &
                           (Capacity - 1U);
        std::size_t first_tombstone = Capacity;
        for (std::size_t probe = 0U; probe < Capacity; ++probe) {
            Entry& entry = entries_[slot];
            if (entry.state == EntryState::Tombstone &&
                first_tombstone == Capacity) {
                first_tombstone = slot;
            }
            if (entry.state == EntryState::Empty) {
                Entry& destination = first_tombstone == Capacity
                    ? entry
                    : entries_[first_tombstone];
                destination.id = id;
                destination.index = index;
                destination.state = EntryState::Occupied;
                return true;
            }
            if (entry.state == EntryState::Occupied && entry.id == id) {
                return false;
            }
            slot = (slot + 1U) & (Capacity - 1U);
        }
        if (first_tombstone != Capacity) {
            Entry& destination = entries_[first_tombstone];
            destination.id = id;
            destination.index = index;
            destination.state = EntryState::Occupied;
            return true;
        }
        return false;
    }

    [[nodiscard]] std::optional<std::size_t> find(const Id id) const noexcept {
        if (!id) {
            return std::nullopt;
        }
        std::size_t slot = static_cast<std::size_t>(mix_id(id.value())) &
                           (Capacity - 1U);
        for (std::size_t probe = 0U; probe < Capacity; ++probe) {
            const Entry& entry = entries_[slot];
            if (entry.state == EntryState::Empty) {
                return std::nullopt;
            }
            if (entry.state == EntryState::Occupied && entry.id == id) {
                return entry.index;
            }
            slot = (slot + 1U) & (Capacity - 1U);
        }
        return std::nullopt;
    }

    [[nodiscard]] bool erase(const Id id) noexcept {
        if (!id) {
            return false;
        }
        std::size_t slot = static_cast<std::size_t>(mix_id(id.value())) &
                           (Capacity - 1U);
        for (std::size_t probe = 0U; probe < Capacity; ++probe) {
            Entry& entry = entries_[slot];
            if (entry.state == EntryState::Empty) {
                return false;
            }
            if (entry.state == EntryState::Occupied && entry.id == id) {
                entry.state = EntryState::Tombstone;
                return true;
            }
            slot = (slot + 1U) & (Capacity - 1U);
        }
        return false;
    }

private:
    enum class EntryState : std::uint8_t {
        Empty,
        Occupied,
        Tombstone,
    };

    struct Entry final {
        Id id{};
        std::size_t index{};
        EntryState state{EntryState::Empty};
    };

    std::size_t Capacity;
    std::vector<Entry> entries_;
};

struct NumericCandidate final {
    VenueId venue{};
    RationalConversion price_conversion{};
    RationalConversion quantity_conversion{};
    VenueCapabilities capabilities{};
    Quantity allocation_cap{};
    std::uint32_t aggressive_priority{};
    std::uint32_t passive_priority{};
    std::uint64_t configured_latency_ns{};
    AdminState admin_state{AdminState::Up};

    static NumericCandidate from(const CandidateHandle& candidate) noexcept {
        return {candidate.venue, candidate.price_conversion, candidate.quantity_conversion,
                candidate.capabilities, candidate.allocation_cap, candidate.aggressive_priority,
                candidate.passive_priority, candidate.configured_latency_ns, candidate.admin_state};
    }

    bool operator==(const NumericCandidate&) const = default;
};

struct FixedCandidateSet final {
    InstrumentId instrument{};
    std::array<NumericCandidate, kMaximumCandidatesPerInstrument> candidates{};
    std::uint16_t count{};
};

struct InstrumentSlot final {
    InstrumentRiskLimit limit{};
    RoutingAlgorithm algorithm{RoutingAlgorithm::Unassigned};
    Quantity outstanding{};
    std::uint64_t open_parents{};
    std::uint64_t open_children{};
};

struct VenueSlot final {
    VenueRiskLimit limit{};
    Quantity outstanding{};
    std::uint64_t tx_credit_generation{};
    std::uint64_t throttle_generation{};
    std::uint32_t reported_normal_tx_credits{};
    std::uint32_t reported_cancel_tx_credits{};
    std::uint32_t reported_throttle_credits{};
    std::uint32_t reserved_normal_tx_credits{};
    std::uint32_t reserved_cancel_tx_credits{};
    std::uint32_t reserved_throttle_credits{};
};

struct FixedViews final {
    std::array<const BookSlotView*, kMaximumCandidatesPerInstrument>
        by_candidate{};
};

[[nodiscard]] bool map_views(
    const FixedCandidateSet& candidates,
    const InstrumentId instrument,
    const std::span<const BookSlotView> views,
    FixedViews& output) noexcept {
    if (views.size() > candidates.count) {
        return false;
    }
    for (const BookSlotView& view : views) {
        if (!view.valid() || view.instrument != instrument) {
            return false;
        }
        std::size_t candidate_index = kInvalidIndex;
        for (std::size_t index = 0U; index < candidates.count; ++index) {
            if (candidates.candidates[index].venue == view.venue) {
                candidate_index = index;
                break;
            }
        }
        if (candidate_index == kInvalidIndex ||
            output.by_candidate[candidate_index] != nullptr) {
            return false;
        }
        output.by_candidate[candidate_index] = &view;
    }
    return true;
}

void exclude_once(
    RoutePlan& plan,
    const VenueId venue,
    const CandidateExclusionReason reason) noexcept {
    for (std::size_t index = 0U; index < plan.exclusion_count; ++index) {
        if (plan.exclusions[index].venue == venue) {
            return;
        }
    }
    if (plan.exclusion_count < plan.exclusions.size()) {
        plan.exclusions[plan.exclusion_count++] = CandidateExclusion{venue, reason};
    }
}

[[nodiscard]] constexpr bool price_is_executable(
    const Side side,
    const Price price,
    const Price limit) noexcept {
    return side == Side::Buy ? price <= limit : price >= limit;
}

[[nodiscard]] constexpr bool price_precedes(
    const Side side,
    const Price lhs,
    const Price rhs) noexcept {
    return side == Side::Buy ? lhs < rhs : lhs > rhs;
}

[[nodiscard]] const md::Level& opposite_level(
    const md::BookView& book,
    const Side side,
    const std::size_t index) noexcept {
    return side == Side::Buy ? book.asks[index] : book.bids[index];
}

[[nodiscard]] std::size_t opposite_level_count(
    const md::BookView& book,
    const Side side) noexcept {
    return side == Side::Buy ? book.ask_count : book.bid_count;
}

[[nodiscard]] bool same_pin(
    const DataplaneCandidatePin& lhs,
    const DataplaneCandidatePin& rhs) noexcept {
    return lhs == rhs;
}

[[nodiscard]] bool equivalent_plan(
    const RoutePlan& lhs,
    const RoutePlan& rhs) noexcept {
    if (lhs.parent != rhs.parent ||
        lhs.kernel_state_generation != rhs.kernel_state_generation ||
        lhs.candidate_table_generation != rhs.candidate_table_generation ||
        lhs.risk_generation != rhs.risk_generation ||
        lhs.next_child_order_id != rhs.next_child_order_id ||
        lhs.next_dispatch_attempt_id != rhs.next_dispatch_attempt_id ||
        lhs.candidate_pin_count != rhs.candidate_pin_count ||
        lhs.allocation_count != rhs.allocation_count ||
        lhs.exclusion_count != rhs.exclusion_count ||
        lhs.allocated != rhs.allocated || lhs.remainder != rhs.remainder ||
        lhs.remainder_reason != rhs.remainder_reason ||
        lhs.reject_reason != rhs.reject_reason ||
        lhs.observed_truncated_depth != rhs.observed_truncated_depth) {
        return false;
    }
    for (std::size_t index = 0U; index < lhs.candidate_pin_count; ++index) {
        if (lhs.candidate_pins[index] != rhs.candidate_pins[index]) {
            return false;
        }
    }
    for (std::size_t index = 0U; index < lhs.allocation_count; ++index) {
        if (lhs.allocations[index] != rhs.allocations[index]) {
            return false;
        }
        if (lhs.planned_children[index] != rhs.planned_children[index]) {
            return false;
        }
    }
    for (std::size_t index = 0U; index < lhs.exclusion_count; ++index) {
        if (lhs.exclusions[index] != rhs.exclusions[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool equivalent_wire_ownership(
    const RoutePlan& lhs,
    const RoutePlan& rhs) noexcept {
    if (lhs.allocation_count != rhs.allocation_count) {
        return false;
    }
    for (std::size_t index{}; index < lhs.allocation_count; ++index) {
        const PlannedChild& left = lhs.planned_children[index];
        const PlannedChild& right = rhs.planned_children[index];
        if (left.child_order_id != right.child_order_id ||
            left.dispatch_attempt_id != right.dispatch_attempt_id ||
            left.wire_identity != right.wire_identity || left.cancel_wire != right.cancel_wire ||
            left.venue_session_id != right.venue_session_id ||
            left.venue_session_epoch != right.venue_session_epoch ||
            left.ownership_generation != right.ownership_generation) {
            return false;
        }
    }
    return true;
}

}  // namespace

struct RouteKernel::Impl final {
    struct Reservation final : LiveChild {
        std::uint64_t ownership_generation{};
        WireIdentityKey wire_identity_key{};
        std::uint16_t venue_index{};
        std::uint64_t tx_credit_generation{};
        std::uint64_t throttle_generation{};
        std::uint16_t normal_tx_credit_delta{};
        std::uint16_t cancel_tx_credit_delta{};
        std::uint16_t throttle_credit_delta{};
        bool released{};
        bool recovered{};
        bool reconciled{};
        bool cancel_pending{};
        bool cancel_queued{};
        std::uint64_t pending_client_request_id{};
        std::uint64_t pending_client_sequence{};
        std::uint64_t pending_client_session_epoch{};
        std::uint64_t pending_cancel_attempt_id{};
        std::size_t pending_reports{};
        std::uint8_t reserved_ack_credits{};
        std::uint64_t reserved_fill_credits{};
        std::uint8_t reserved_terminal_credits{};

        [[nodiscard]] std::size_t total_reserved_credits() const noexcept {
            return static_cast<std::size_t>(reserved_ack_credits) +
                   static_cast<std::size_t>(reserved_fill_credits) +
                   static_cast<std::size_t>(reserved_terminal_credits);
        }
    };

    enum class ParentSlotState : std::uint8_t {
        Empty,
        Occupied,
        Tombstone,
    };

    struct ParentReservation final {
        ParentSlotState state{ParentSlotState::Empty};
        ParentOrderId parent{};
        LiveParent live{};
        std::uint16_t instrument_index{};
        std::uint16_t child_count{};
        std::uint16_t released_count{};
        std::array<Reservation, kMaximumCandidatesPerInstrument> children{};
    };

    struct Execution final {
        VenueId venue{};
        std::uint64_t epoch{};
        std::array<char, 128> id{};
        std::uint8_t id_size{};
        ChildOrderId child{};
        adapters::ExecutionKind kind{};
        NormalizedOrderStatus status{};
        Quantity cumulative{};
        Quantity last{};
        Price price{};
        bool pending{};
    };

    std::vector<InstrumentSlot> instruments;
    std::vector<VenueSlot> venues;
    std::vector<FixedCandidateSet> candidate_sets;
    FixedIndexMap<InstrumentId, kInstrumentMapCapacity> instrument_index{};
    FixedIndexMap<VenueId, kVenueMapCapacity> venue_index{};
    FixedIndexMap<InstrumentId, kInstrumentMapCapacity> candidate_set_index{};
    FixedIndexMap<ChildOrderId, kChildMapCapacity> child_index{};
    FixedIndexMap<WireIdentityKey, kChildMapCapacity> wire_identity_index{};
    FixedIndexMap<WireIdentityKey, kChildMapCapacity> identities{};
    std::vector<ParentReservation> parents;
    std::vector<ParentSlotState> parent_slot_states;
    FixedIndexMap<ParentOrderId, kMaximumActiveParents> parent_index;
    std::vector<Execution> executions;
    risk::RiskKernel* account_limits{};
    std::vector<LiveChild> archived;
    std::vector<LiveParent> completed;
    FixedIndexMap<ParentOrderId, kMaximumActiveParents> completed_index;
    std::array<WireIdentityPlannerBinding, kMaximumDataplaneVenues>
        wire_identity_planners{};
    std::size_t instrument_count{};
    std::size_t venue_count{};
    std::size_t candidate_set_count{};
    std::size_t active_parents{};
    std::size_t maximum_aggressive_venues{};
    std::uint64_t candidate_generation{};
    std::uint64_t configured_risk_generation{};
    std::uint64_t state_generation{1U};
    std::uint64_t next_child_order_id{1U};
    std::uint64_t next_dispatch_attempt_id{1U};
    std::uint64_t last_started_attempt{};
    std::size_t unreconciled_children{};
    std::size_t execution_key_capacity{};
    std::size_t occupied_execution_keys{};
    std::size_t reserved_execution_keys{};
    std::uint64_t execution_capacity_refusals{};
    WireIdentityMode wire_identity_mode{WireIdentityMode::RequireRegistered};
    std::size_t wire_identity_planner_count{};
    bool kill_switch{};
    bool routing_enabled{true};
    bool recovery_only{};
    std::vector<std::uint64_t> execution_occupancy_bits;

    struct SavedParentSlot final {
        std::size_t slot{};
        ParentReservation value{};
    };

    struct SavedScalars final {
        std::uint64_t candidate_generation{};
        std::uint64_t state_generation{};
        std::uint64_t next_child_order_id{};
        std::uint64_t next_dispatch_attempt_id{};
        std::uint64_t last_started_attempt{};
        std::size_t active_parents{};
        std::size_t unreconciled_children{};
        std::size_t occupied_execution_keys{};
        std::size_t reserved_execution_keys{};
        std::uint64_t execution_capacity_refusals{};
        std::array<WireIdentityPlannerBinding, kMaximumDataplaneVenues>
            wire_identity_planners{};
        bool kill_switch{};
        bool routing_enabled{true};
        bool recovery_only{};
    };

    bool transition_active{};
    bool candidate_sets_touched{};
    SavedScalars saved_scalars{};
    std::size_t transition_archived_size{};
    std::size_t transition_completed_size{};
    std::vector<InstrumentSlot> saved_instruments;
    std::vector<VenueSlot> saved_venues;
    std::vector<FixedCandidateSet> saved_candidate_sets;
    std::vector<std::uint64_t> dirty_parent_bits;
    std::vector<std::size_t> dirty_parent_indices;
    std::vector<SavedParentSlot> saved_parent_slots;
    std::vector<std::uint64_t> dirty_execution_bits;
    std::vector<std::size_t> dirty_execution_indices;
    std::vector<std::size_t> inserted_execution_slots;
    std::vector<std::size_t> cleared_pending_execution_slots;
    std::vector<WireIdentityKey> pending_identity_keys;

    Impl(
        const CoreConfiguration& configuration,
        const CandidateTable& candidate_table,
        const WireIdentityMode configured_wire_identity_mode,
        const std::span<const WireIdentityPlannerBinding>
            configured_wire_identity_planners,
        const KernelCapacities capacities)
        : instruments(configuration.risk.instruments.size()),
          venues(configuration.risk.venues.size()),
          candidate_sets(candidate_table.entries().size()),
          child_index(bound_parents(capacities.parents) * kMaximumCandidatesPerInstrument * 2),
          wire_identity_index(bound_parents(capacities.parents) * kMaximumCandidatesPerInstrument * 2),
          identities(identity_capacity(capacities)),
          parents(bound_parents(capacities.parents)),
          parent_slot_states(bound_parents(capacities.parents), ParentSlotState::Empty),
          parent_index(completed_map_capacity(bound_parents(capacities.parents))),
          executions(execution_table_capacity(capacities.executions)),
          completed_index(completed_map_capacity(capacities.completed_parents)),
          maximum_aggressive_venues(configuration.maximum_aggressive_venues),
          candidate_generation(candidate_table.generation()),
          configured_risk_generation(configuration.risk.generation),
          execution_key_capacity(capacities.executions),
          wire_identity_mode(configured_wire_identity_mode),
          execution_occupancy_bits((executions.size() + 63U) / 64U, 0ULL),
          saved_instruments(configuration.risk.instruments.size()),
          saved_venues(configuration.risk.venues.size()),
          saved_candidate_sets(candidate_table.entries().size()),
          dirty_parent_bits((parents.size() + 63U) / 64U, 0ULL),
          dirty_execution_bits((executions.size() + 63U) / 64U, 0ULL) {
        if (capacities.executions == 0 || maximum_aggressive_venues == 0U ||
            maximum_aggressive_venues > kMaximumCandidatesPerInstrument ||
            candidate_generation == 0U || configured_risk_generation == 0U ||
            configuration.risk.instruments.empty() ||
            configuration.risk.venues.empty() ||
            instruments.size() > kMaximumDataplaneInstruments ||
            venues.size() > kMaximumDataplaneVenues ||
            candidate_sets.size() > kMaximumDataplaneInstruments ||
             (wire_identity_mode != WireIdentityMode::ReferenceGeneric &&
              wire_identity_mode != WireIdentityMode::RequireRegistered) ||
             configured_wire_identity_planners.size() >
                 wire_identity_planners.size()) {
            throw std::invalid_argument("dataplane configuration exceeds bounds");
        }
        archived.reserve(capacities.archived_children);
        completed.reserve(capacities.completed_parents);
        dirty_parent_indices.reserve(parents.size());
        saved_parent_slots.reserve(parents.size());
        const std::size_t max_exec_mutations =
            std::min<std::size_t>(executions.size(), capacities.executions);
        dirty_execution_indices.reserve(max_exec_mutations);
        inserted_execution_slots.reserve(16U);
        cleared_pending_execution_slots.reserve(max_exec_mutations);
        pending_identity_keys.reserve(
            2U * parents.size() * kMaximumCandidatesPerInstrument);

        for (const InstrumentRiskLimit& limit : configuration.risk.instruments) {
            if (!limit.instrument || !limit.maximum_parent_quantity ||
                !limit.maximum_child_quantity ||
                limit.maximum_parent_notional.units == 0U ||
                limit.maximum_child_notional.units == 0U ||
                limit.minimum_price.units <= 0 ||
                limit.maximum_price < limit.minimum_price ||
                limit.maximum_open_parents == 0U ||
                limit.maximum_open_children == 0U ||
                !limit.maximum_gross_outstanding ||
                !instrument_index.insert(limit.instrument, instrument_count)) {
                throw std::invalid_argument("invalid or duplicate instrument risk limit");
            }
            instruments[instrument_count++].limit = limit;
        }

        for (const InstrumentAlgorithm& binding : configuration.algorithms) {
            auto* slot = find_instrument(binding.instrument);
            if (slot == nullptr || slot->algorithm != RoutingAlgorithm::Unassigned ||
                (binding.algorithm != RoutingAlgorithm::PricePriority &&
                 binding.algorithm != RoutingAlgorithm::Adaptive)) {
                throw std::invalid_argument("invalid or duplicate instrument algorithm");
            }
            slot->algorithm = binding.algorithm;
        }

        for (const VenueRiskLimit& limit : configuration.risk.venues) {
            if (!limit.venue || !limit.maximum_outstanding ||
                !venue_index.insert(limit.venue, venue_count)) {
                throw std::invalid_argument("invalid or duplicate venue risk limit");
            }
            venues[venue_count++].limit = limit;
        }

        for (const CandidateSet& source_set : candidate_table.entries()) {
            if (!source_set.instrument || source_set.candidates.empty() ||
                source_set.candidates.size() > kMaximumCandidatesPerInstrument ||
                !candidate_set_index.insert(
                    source_set.instrument,
                    candidate_set_count)) {
                throw std::invalid_argument("invalid or duplicate bounded candidate set");
            }
            FixedCandidateSet& target_set = candidate_sets[candidate_set_count++];
            target_set.instrument = source_set.instrument;
            target_set.count = static_cast<std::uint16_t>(
                source_set.candidates.size());
            for (std::size_t index = 0U; index < source_set.candidates.size(); ++index) {
                const CandidateHandle& source = source_set.candidates[index];
                if (!source.venue || !source.allocation_cap ||
                    (source.admin_state != AdminState::Up &&
                     source.admin_state != AdminState::Down) ||
                    (!source.capabilities.aggressive_ioc &&
                     !source.capabilities.passive_gtc)) {
                    throw std::invalid_argument("invalid bounded candidate");
                }
                for (std::size_t prior = 0U; prior < index; ++prior) {
                    if (target_set.candidates[prior].venue == source.venue) {
                        throw std::invalid_argument("duplicate candidate venue");
                    }
                }
                target_set.candidates[index] = NumericCandidate::from(source);
            }
        }

        for (const WireIdentityPlannerBinding& binding :
             configured_wire_identity_planners) {
            if (!binding.venue || binding.venue_session_id == 0U ||
                binding.venue_session_epoch == 0U || binding.planner == nullptr ||
                !venue_index.find(binding.venue)) {
                throw std::invalid_argument("invalid wire-identity planner binding");
            }
            for (std::size_t prior{}; prior < wire_identity_planner_count;
                 ++prior) {
                if (wire_identity_planners[prior].venue == binding.venue) {
                    throw std::invalid_argument("duplicate wire-identity planner binding");
                }
            }
            wire_identity_planners[wire_identity_planner_count++] = binding;
        }

        if (wire_identity_mode == WireIdentityMode::RequireRegistered) {
            for (std::size_t set_index{};
                 set_index < candidate_set_count;
                 ++set_index) {
                const FixedCandidateSet& candidate_set =
                    candidate_sets[set_index];
                for (std::size_t candidate_index{};
                     candidate_index < candidate_set.count;
                     ++candidate_index) {
                    const VenueId candidate_venue =
                        candidate_set.candidates[candidate_index].venue;
                    bool covered{};
                    for (std::size_t planner_index{};
                         planner_index < wire_identity_planner_count;
                         ++planner_index) {
                        if (wire_identity_planners[planner_index].venue ==
                            candidate_venue) {
                            covered = true;
                            break;
                        }
                    }
                    if (!covered) {
                        throw std::invalid_argument(
                            "missing wire-identity planner for candidate venue");
                    }
                }
            }
        }
    }

    [[nodiscard]] const FixedCandidateSet* find_candidates(
        const InstrumentId instrument) const noexcept {
        const auto index = candidate_set_index.find(instrument);
        return index ? &candidate_sets[*index] : nullptr;
    }

    [[nodiscard]] const InstrumentSlot* find_instrument(
        const InstrumentId instrument) const noexcept {
        const auto index = instrument_index.find(instrument);
        return index ? &instruments[*index] : nullptr;
    }

    [[nodiscard]] InstrumentSlot* find_instrument(
        const InstrumentId instrument) noexcept {
        const auto index = instrument_index.find(instrument);
        return index ? &instruments[*index] : nullptr;
    }

    [[nodiscard]] const VenueSlot* find_venue(
        const VenueId venue) const noexcept {
        const auto index = venue_index.find(venue);
        return index ? &venues[*index] : nullptr;
    }

    [[nodiscard]] VenueSlot* find_venue(const VenueId venue) noexcept {
        const auto index = venue_index.find(venue);
        return index ? &venues[*index] : nullptr;
    }

    [[nodiscard]] const WireIdentityPlannerBinding* find_wire_identity_planner(
        const VenueId venue) const noexcept {
        for (std::size_t index{}; index < wire_identity_planner_count; ++index) {
            if (wire_identity_planners[index].venue == venue) {
                return &wire_identity_planners[index];
            }
        }
        return nullptr;
    }

    static std::size_t bound_parents(std::size_t requested) {
        if (!requested || requested > kMaximumActiveParents)
            throw std::invalid_argument("invalid route kernel parent capacity");
        return requested;
    }

    static std::size_t execution_table_capacity(std::size_t requested) {
        if (!requested || requested > std::numeric_limits<std::size_t>::max() / 2U)
            throw std::invalid_argument("dataplane configuration exceeds bounds");
        return requested * 2U;
    }

    void mark_execution_occupied(const std::size_t pos) noexcept {
        execution_occupancy_bits[pos >> 6U] |= (std::uint64_t{1U} << (pos & 63U));
    }

    void clear_execution_occupied(const std::size_t pos) noexcept {
        execution_occupancy_bits[pos >> 6U] &= ~(std::uint64_t{1U} << (pos & 63U));
    }

    template <class Function>
    void for_each_occupied_execution(Function&& fn) const {
        for (std::size_t word_index = 0U;
             word_index < execution_occupancy_bits.size();
             ++word_index) {
            std::uint64_t word = execution_occupancy_bits[word_index];
            while (word != 0ULL) {
                const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
                const std::size_t pos = (word_index << 6U) + bit;
                if (!fn(pos, executions[pos])) return;
                word &= (word - 1ULL);
            }
        }
    }

    template <class Function>
    void for_each_occupied_execution(Function&& fn) {
        for (std::size_t word_index = 0U;
             word_index < execution_occupancy_bits.size();
             ++word_index) {
            std::uint64_t word = execution_occupancy_bits[word_index];
            while (word != 0ULL) {
                const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
                const std::size_t pos = (word_index << 6U) + bit;
                if (!fn(pos, executions[pos])) return;
                word &= (word - 1ULL);
            }
        }
    }

    void clear_dirty_tracking() noexcept {
        for (const std::size_t slot : dirty_parent_indices) {
            dirty_parent_bits[slot >> 6U] = 0ULL;
        }
        dirty_parent_indices.clear();
        saved_parent_slots.clear();
        for (const std::size_t pos : dirty_execution_indices) {
            dirty_execution_bits[pos >> 6U] = 0ULL;
        }
        dirty_execution_indices.clear();
        inserted_execution_slots.clear();
        cleared_pending_execution_slots.clear();
        pending_identity_keys.clear();
        candidate_sets_touched = false;
        transition_archived_size = archived.size();
        transition_completed_size = completed.size();
    }

    void touch_parent_slot(const std::size_t slot) noexcept {
        if (slot >= parents.size()) return;
        const std::uint64_t mask = std::uint64_t{1U} << (slot & 63U);
        auto& word = dirty_parent_bits[slot >> 6U];
        if ((word & mask) != 0ULL) return;
        word |= mask;
        dirty_parent_indices.push_back(slot);
        if (transition_active) {
            saved_parent_slots.push_back(SavedParentSlot{slot, parents[slot]});
        }
    }

    void sync_parent_slot_index_before_overwrite(const std::size_t slot) noexcept {
        if (parents[slot].state == ParentSlotState::Occupied) {
            static_cast<void>(parent_index.erase(parents[slot].parent));
        }
    }

    void sync_parent_slot_index_after_write(const std::size_t slot) noexcept {
        parent_slot_states[slot] = parents[slot].state;
        if (parents[slot].state == ParentSlotState::Occupied) {
            static_cast<void>(parent_index.insert(parents[slot].parent, slot));
        }
    }

    void mark_execution_dirty(const std::size_t pos) noexcept {
        if (pos >= executions.size()) return;
        const std::uint64_t mask = std::uint64_t{1U} << (pos & 63U);
        auto& word = dirty_execution_bits[pos >> 6U];
        if ((word & mask) != 0ULL) return;
        word |= mask;
        dirty_execution_indices.push_back(pos);
    }

    void touch_execution_inserted(const std::size_t pos) noexcept {
        mark_execution_dirty(pos);
        if (transition_active) {
            inserted_execution_slots.push_back(pos);
        }
    }

    void touch_execution_pending_cleared(const std::size_t pos) noexcept {
        mark_execution_dirty(pos);
        if (transition_active) {
            cleared_pending_execution_slots.push_back(pos);
        }
    }

    static std::size_t identity_capacity(KernelCapacities limits) {
        const auto live = bound_parents(limits.parents) * kMaximumCandidatesPerInstrument;
        if (limits.archived_children >= std::numeric_limits<std::size_t>::max() / 8 - live)
            throw std::invalid_argument("wire identity retention capacity too large");
        return 4U * (live + limits.archived_children);
    }

    void reset_identities() noexcept { identities.clear(); }

    static WireIdentityKey key(const LiveChild& c, const InlineWireIdentity& id) noexcept {
        return make_wire_identity_key(c.venue, c.venue_session_id, c.venue_session_epoch, id);
    }

    bool remember_identities(const LiveChild& c) noexcept {
        if (!identities.insert(key(c, c.wire_identity), 0)) return false;
        if (!c.cancel_wire.size || identities.insert(key(c, c.cancel_wire), 0)) return true;
        static_cast<void>(identities.erase(key(c, c.wire_identity)));
        return false;
    }

    // Finalize wire history only once every active index is installed, and
    // before modifying counters. Preserve both sets of indexes on failed admission.
    bool finish_child_indexes(const ParentReservation& row) noexcept {
        for (std::size_t i = 0; i < row.child_count; ++i) {
            if (remember_identities(row.children[i])) continue;
            for (std::size_t n = 0; n < i; ++n) {
                const auto& prior = row.children[n];
                static_cast<void>(identities.erase(key(prior, prior.wire_identity)));
                if (prior.cancel_wire.size) static_cast<void>(identities.erase(key(prior, prior.cancel_wire)));
            }
            for (std::size_t n = 0; n < row.child_count; ++n) {
                static_cast<void>(child_index.erase(row.children[n].child));
                static_cast<void>(wire_identity_index.erase(row.children[n].wire_identity_key));
            }
            return false;
        }
        if (transition_active) {
            for (std::size_t i = 0; i < row.child_count; ++i) {
                pending_identity_keys.push_back(key(row.children[i], row.children[i].wire_identity));
                if (row.children[i].cancel_wire.size) {
                    pending_identity_keys.push_back(key(row.children[i], row.children[i].cancel_wire));
                }
            }
        }
        return true;
    }

    static std::size_t completed_map_capacity(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / 4)
            throw std::invalid_argument("completed parent capacity exceeds addressable index");
        return std::max(std::size_t{2}, count * 2);
    }

    bool can_archive(const ParentReservation& row) const noexcept {
        return row.released_count == row.child_count &&
               (row.live.state == ParentState::Canceled || row.live.state == ParentState::Filled ||
                row.live.state == ParentState::Rejected) &&
               completed.size() < completed.capacity() && row.child_count <= archived.capacity() - archived.size();
    }

    void archive_for_reuse(const ParentReservation& row) noexcept {
        if (row.state != ParentSlotState::Occupied) return;
        // insertion_slot reserved the complete historical image before commit.
        completed.push_back(row.live);
        (void)completed_index.insert(row.parent, completed.size() - 1);
        for (std::size_t i = 0; i < row.child_count; ++i) archived.push_back(row.children[i]);
    }

    [[nodiscard]] bool replacing(const ParentOrder& order) const noexcept {
        const auto i = parent_slot(order.id);
        if (i == kInvalidIndex) return false;
        const auto& row = parents[i];
        return row.released_count == row.child_count && row.live.state == ParentState::Routing &&
               row.live.pending_replace && row.live.current == order;
    }

    Reservation* active_child(ChildOrderId id) noexcept {
        const auto location = child_index.find(id);
        if (!location) return nullptr;
        auto& row = parents[*location / kMaximumCandidatesPerInstrument];
        auto& reservation = row.children[*location % kMaximumCandidatesPerInstrument];
        return reservation.child == id && !reservation.released ? &reservation : nullptr;
    }

    Reservation* from_wire(VenueId venue, std::uint64_t epoch, std::string_view wire) noexcept {
        if (wire.empty() || wire.size() > kInlineWireIdentityBytes) return nullptr;
        InlineWireIdentity identity;
        identity.size = static_cast<std::uint8_t>(wire.size());
        std::memcpy(identity.bytes.data(), wire.data(), wire.size());
        const auto* binding = find_wire_identity_planner(venue);
        const auto key = make_wire_identity_key(venue, binding ? binding->venue_session_id : 1,
                                                epoch, identity);
        if (const auto i = wire_identity_index.find(key)) {
            auto& r = parents[*i / kMaximumCandidatesPerInstrument].children[*i % kMaximumCandidatesPerInstrument];
            if (r.venue == venue && r.venue_session_epoch == epoch && r.wire_identity == identity && !r.released)
                return &r;
        }
        // A cancel reject can name the cancel ClOrdID. Reconnects may also
        // deliver a report for an earlier session binding.
        for (auto& row : parents) {
            if (row.state != ParentSlotState::Occupied) continue;
            for (std::size_t i = 0; i < row.child_count; ++i) {
                auto& r = row.children[i];
                if (!r.released && r.venue == venue && r.venue_session_epoch == epoch &&
                    (r.wire_identity == identity || r.cancel_wire == identity)) return &r;
            }
        }
        return nullptr;
    }

    std::size_t execution_slot(VenueId venue, std::uint64_t epoch, std::string_view id) const noexcept {
        auto hash = mix_id(static_cast<std::uint64_t>(venue.value()) ^ mix_id(epoch));
        for (const unsigned char ch : id) hash = (hash ^ ch) * 1099511628211ULL;
        auto pos = static_cast<std::size_t>(hash % executions.size());
        for (std::size_t i = 0; i < executions.size(); ++i) {
            const auto& e = executions[pos];
            if (!e.venue || (e.venue == venue && e.epoch == epoch &&
                std::string_view(e.id.data(), e.id_size) == id)) return pos;
            pos = (pos + 1) % executions.size();
        }
        return kInvalidIndex;
    }

    bool release_account_quantity(ParentOrderId parent, Quantity amount, bool fill, LiveResult& result) noexcept {
        if (!account_limits || !amount) return true;
        const auto status = fill ? account_limits->fill(parent, amount) : account_limits->release(parent, amount);
        if (status == risk::RiskAccountingStatus::Applied) return true;
        recovery_only = true;
        routing_enabled = false;
        result.status = LiveStatus::Rejected;
        result.error = CommandError::InvalidCommand;
        return false;
    }

    void book_fill(ParentReservation& p, Reservation& r, Quantity delta, LiveResult& result) noexcept {
        if (!release_account_quantity(p.parent, delta, true, result)) return;
        r.filled.units += delta.units;
        p.live.filled.units += delta.units;
        r.quantity.units -= delta.units;
        instruments[p.instrument_index].outstanding.units -= delta.units;
        venues[r.venue_index].outstanding.units -= delta.units;
        result.fill_delta.units += delta.units;
        result.risk_released.units += delta.units;
    }

    static void refresh_recovered_parent(ParentReservation& p) noexcept {
        if (p.released_count == p.child_count) {
            p.live.remainder = Quantity{p.live.requested_total.units - p.live.filled.units};
            p.live.state = p.live.remainder ? ParentState::Canceled : ParentState::Filled;
            return;
        }
        p.live.state = ParentState::Active;
        for (std::size_t i = 0; i < p.child_count; ++i) {
            const auto& child = p.children[i];
            if (child.released) continue;
            if (!child.reconciled) {
                p.live.state = ParentState::Suspended;
                return;
            }
            if (child.cancel_pending) p.live.state = ParentState::CancelPending;
        }
    }

    [[nodiscard]] static std::optional<std::size_t> required_execution_keys_for_plan(
        const RoutePlan& plan) noexcept {
        std::size_t total = 0U;
        for (std::size_t i = 0U; i < plan.allocation_count; ++i) {
            const std::uint64_t venue_units = plan.allocations[i].venue_quantity.units;
            if (venue_units == 0U ||
                venue_units > std::numeric_limits<std::size_t>::max() - 2U) {
                return std::nullopt;
            }
            const std::size_t child_keys = static_cast<std::size_t>(venue_units) + 2U;
            if (child_keys > std::numeric_limits<std::size_t>::max() - total) {
                return std::nullopt;
            }
            total += child_keys;
        }
        return total;
    }

    [[nodiscard]] std::size_t unreserved_execution_slots() const noexcept {
        const std::size_t used = occupied_execution_keys > execution_key_capacity
            ? execution_key_capacity
            : occupied_execution_keys +
                  std::min(execution_key_capacity - occupied_execution_keys, reserved_execution_keys);
        return execution_key_capacity - used;
    }

    static void refresh_active_parent_state(ParentReservation& p) noexcept {
        if (p.released_count == p.child_count) return;
        for (std::size_t i = 0; i < p.child_count; ++i) {
            const auto& child = p.children[i];
            if (child.released) continue;
            if (child.state == ChildState::Ambiguous || child.pending_reports ||
                (child.recovered && !child.reconciled)) {
                p.live.state = ParentState::Suspended;
                return;
            }
        }
        if (p.live.pending_replace) {
            p.live.state = ParentState::ReplacePending;
            return;
        }
        for (std::size_t i = 0; i < p.child_count; ++i) {
            const auto& child = p.children[i];
            if (!child.released && child.cancel_pending) {
                p.live.state = ParentState::CancelPending;
                return;
            }
        }
        p.live.state = ParentState::Active;
    }

    static void emit_cancel_if_ready(Reservation& r, LiveResult& out) noexcept {
        if (r.released || !r.cancel_pending || r.dispatch_pending ||
            r.pending_cancel_attempt_id != 0U || r.cancel_queued) {
            return;
        }
        for (std::size_t i = 0; i < out.cancel_count; ++i) {
            if (out.cancel_children[i] == r.child) return;
        }
        r.cancel_queued = true;
        out.cancel_children[out.cancel_count++] = r.child;
    }

    void terminal(ParentReservation& p, Reservation& r, ChildState state, LiveResult& result) noexcept {
        if (!release_account_quantity(p.parent, r.quantity, false, result)) return;
        auto& inst = instruments[p.instrument_index];
        inst.outstanding.units -= r.quantity.units;
        venues[r.venue_index].outstanding.units -= r.quantity.units;
        result.risk_released.units += r.quantity.units;
        r.quantity = Quantity{};
        const std::size_t unused_credits = r.total_reserved_credits();
        reserved_execution_keys -= std::min(reserved_execution_keys, unused_credits);
        r.reserved_ack_credits = 0U;
        r.reserved_fill_credits = 0U;
        r.reserved_terminal_credits = 0U;
        --inst.open_children;
        r.released = true;
        r.state = state;
        r.dispatch_pending = false;
        r.cancel_pending = false;
        r.cancel_queued = false;
        (void)child_index.erase(r.child);
        (void)wire_identity_index.erase(r.wire_identity_key);
        ++p.released_count;
        if (r.recovered && !r.reconciled) { --unreconciled_children; r.reconciled = true; }
        if (p.released_count != p.child_count) {
            refresh_active_parent_state(p);
            return;
        }
        --inst.open_parents;
        --active_parents;
        if (p.live.pending_replace) {
            const auto target = *p.live.pending_replace;
            if (target.new_total_quantity > p.live.filled) {
                ++p.live.revision;
                p.live.requested_total = target.new_total_quantity;
                p.live.current.quantity = Quantity{target.new_total_quantity.units - p.live.filled.units};
                p.live.current.limit_price = target.new_limit_price;
                p.live.remainder = p.live.current.quantity;
                p.live.state = ParentState::Routing;
                result.replacement = p.live.current;
                return;
            }
            p.live.requested_total = p.live.filled;
            p.live.pending_replace.reset();
        }
        p.live.remainder = Quantity{p.live.requested_total.units - p.live.filled.units};
        p.live.state = p.live.remainder ? ParentState::Canceled : ParentState::Filled;
    }

    LiveResult request_cancels(ParentReservation& p) noexcept {
        LiveResult result;
        result.status = LiveStatus::Applied;
        result.parent = p.parent;
        for (std::size_t i = 0; i < p.child_count; ++i) {
            auto& r = p.children[i];
            if (r.released || r.cancel_pending) continue;
            if (r.state == ChildState::Prepared && !r.venue_acknowledged && !r.filled) {
                terminal(p, r, ChildState::Canceled, result);
                if (result.status == LiveStatus::Rejected) return result;
            } else {
                r.cancel_pending = true;
                if (r.state != ChildState::Ambiguous) r.state = ChildState::CancelPending;
                emit_cancel_if_ready(r, result);
            }
        }
        if (p.released_count < p.child_count) refresh_active_parent_state(p);
        ++state_generation;
        return result;
    }

    [[nodiscard]] std::size_t parent_slot(
        const ParentOrderId parent) const noexcept {
        const auto found = parent_index.find(parent);
        return found ? *found : kInvalidIndex;
    }

    [[nodiscard]] std::size_t insertion_slot(
        const ParentOrderId parent,
        bool& duplicate) const noexcept {
        if (const auto found = parent_index.find(parent)) {
            duplicate = true;
            return *found;
        }
        duplicate = false;
        std::size_t first_tombstone = kInvalidIndex;
        std::size_t reusable = kInvalidIndex;
        std::size_t slot = static_cast<std::size_t>(mix_id(parent.value())) % parents.size();
        for (std::size_t probe = 0U; probe < parents.size(); ++probe) {
            const ParentSlotState st = parent_slot_states[slot];
            if (st == ParentSlotState::Empty) {
                return first_tombstone == kInvalidIndex ? slot : first_tombstone;
            }
            if (st == ParentSlotState::Tombstone) {
                if (first_tombstone == kInvalidIndex) {
                    first_tombstone = slot;
                }
            } else if (reusable == kInvalidIndex && can_archive(parents[slot])) {
                reusable = slot;
            }
            slot = (slot + 1U) % parents.size();
        }
        return first_tombstone != kInvalidIndex ? first_tombstone : reusable;
    }
};

namespace {

enum class AdaptiveOverlaySetStatus : std::uint8_t {
    Legacy,
    Active,
    Invalid,
};

[[nodiscard]] bool adaptive_candidate_precedes(
    const policy::RankedCandidate& lhs,
    const policy::RankedCandidate& rhs,
    const Side side,
    const RoutingIntent intent) noexcept {
    if (intent == RoutingIntent::AggressiveIOC &&
        lhs.executable_price != rhs.executable_price) {
        return side == Side::Buy
            ? lhs.executable_price.units < rhs.executable_price.units
            : lhs.executable_price.units > rhs.executable_price.units;
    }
    if (lhs.score.total != rhs.score.total) {
        return lhs.score.total > rhs.score.total;
    }
    if (intent == RoutingIntent::AggressiveIOC &&
        lhs.available_depth != rhs.available_depth) {
        return lhs.available_depth.units > rhs.available_depth.units;
    }
    if (lhs.configured_priority != rhs.configured_priority) {
        return lhs.configured_priority < rhs.configured_priority;
    }
    return lhs.venue < rhs.venue;
}

template <typename ImplType>
[[nodiscard]] AdaptiveOverlaySetStatus validate_adaptive_overlays(
    const ImplType& impl,
    const ParentOrder& parent,
    const FixedCandidateSet& candidates,
    const FixedViews& views,
    const std::uint64_t monotonic_decision_time_ns) noexcept {
    std::size_t present_count{};
    std::size_t applied_count{};
    for (std::size_t index{}; index < candidates.count; ++index) {
        const BookSlotView* const view = views.by_candidate[index];
        if (view == nullptr) {
            continue;
        }
        ++present_count;
        applied_count += view->adaptive_policy.applied ? 1U : 0U;
    }
    if (applied_count == 0U) {
        return impl.find_instrument(parent.instrument)->algorithm == RoutingAlgorithm::PricePriority
            ? AdaptiveOverlaySetStatus::Legacy
            : AdaptiveOverlaySetStatus::Invalid;
    }
    if (impl.find_instrument(parent.instrument)->algorithm != RoutingAlgorithm::Adaptive ||
        present_count != candidates.count || applied_count != candidates.count) {
        return AdaptiveOverlaySetStatus::Invalid;
    }

    const AdaptivePolicyOverlay& reference =
        views.by_candidate[0U]->adaptive_policy;
    if (!reference.valid_shape()) {
        return AdaptiveOverlaySetStatus::Invalid;
    }
    std::array<bool, kMaximumCandidatesPerInstrument> rank_seen{};
    std::array<const policy::RankedCandidate*,
               kMaximumCandidatesPerInstrument>
        evidence_by_rank{};
    std::size_t eligible_count{};
    for (std::size_t index{}; index < candidates.count; ++index) {
        const BookSlotView& view = *views.by_candidate[index];
        const AdaptivePolicyOverlay& overlay = view.adaptive_policy;
        const NumericCandidate& configured = candidates.candidates[index];
        if (!overlay.valid_shape() || overlay.versions != reference.versions ||
            overlay.order != reference.order ||
            overlay.fact_pin.venue != view.venue ||
            overlay.order.parent_order_id != parent.id ||
            overlay.order.instrument != parent.instrument ||
            overlay.order.side != parent.side ||
            overlay.order.intent != parent.intent ||
            overlay.order.quantity != parent.quantity ||
            overlay.order.limit_price != parent.limit_price ||
            overlay.order.decision_monotonic_ns == 0U ||
            overlay.order.decision_monotonic_ns > monotonic_decision_time_ns ||
            overlay.order.decision_utc_ns <
                overlay.versions.compliance_effective_from_utc_ns ||
            (overlay.versions.compliance_effective_until_utc_ns != 0U &&
             overlay.order.decision_utc_ns >=
                 overlay.versions.compliance_effective_until_utc_ns)) {
            return AdaptiveOverlaySetStatus::Invalid;
        }
        if (!overlay.eligible) {
            continue;
        }
        const std::uint32_t expected_priority =
            parent.intent == RoutingIntent::AggressiveIOC
            ? configured.aggressive_priority
            : configured.passive_priority;
        if (!view.has_book ||
            overlay.fact_pin.versions.route_generation !=
                view.adjacency_generation ||
            overlay.fact_pin.versions.market_generation !=
                view.book.view_generation ||
            overlay.fact_pin.versions.risk_generation !=
                impl.configured_risk_generation ||
            overlay.fact_pin.versions.throttle_generation !=
                view.throttle_generation ||
            overlay.fact_pin.versions.tx_credit_generation !=
                view.tx_credit_generation ||
            overlay.fact_pin.versions.fee_generation !=
                overlay.versions.fee_generation ||
            overlay.fact_pin.versions.metric_generation !=
                overlay.versions.metric_generation ||
            overlay.evidence.configured_priority != expected_priority ||
            overlay.rank >= candidates.count || rank_seen[overlay.rank] ||
            overlay.evidence.quote_age_ns >
                overlay.evidence.maximum_quote_age_ns ||
            overlay.evidence.maximum_quote_age_ns != view.maximum_quote_age_ns ||
            overlay.evidence.normal_tx_credits != view.normal_tx_credits ||
            overlay.evidence.throttle_credits != view.throttle_credits ||
            overlay.order.decision_monotonic_ns <
                view.monotonic_receive_time_ns ||
            overlay.evidence.quote_age_ns !=
                overlay.order.decision_monotonic_ns -
                    view.monotonic_receive_time_ns) {
            return AdaptiveOverlaySetStatus::Invalid;
        }
        if (parent.intent == RoutingIntent::AggressiveIOC) {
            const bool consume_asks = parent.side == Side::Buy;
            const std::uint16_t level_count =
                consume_asks ? view.book.ask_count : view.book.bid_count;
            const md::Level& best =
                consume_asks ? view.book.asks[0U] : view.book.bids[0U];
            if (level_count == 0U ||
                overlay.evidence.executable_price != best.price ||
                overlay.evidence.available_depth != best.quantity) {
                return AdaptiveOverlaySetStatus::Invalid;
            }
        } else if (overlay.evidence.executable_price != parent.limit_price) {
            return AdaptiveOverlaySetStatus::Invalid;
        }
        rank_seen[overlay.rank] = true;
        evidence_by_rank[overlay.rank] = &overlay.evidence;
        ++eligible_count;
    }
    for (std::size_t rank{}; rank < eligible_count; ++rank) {
        if (!rank_seen[rank]) {
            return AdaptiveOverlaySetStatus::Invalid;
        }
        if (rank != 0U && adaptive_candidate_precedes(
                *evidence_by_rank[rank],
                *evidence_by_rank[rank - 1U],
                parent.side,
                parent.intent)) {
            return AdaptiveOverlaySetStatus::Invalid;
        }
    }
    return AdaptiveOverlaySetStatus::Active;
}

template <typename ImplType>
[[nodiscard]] RoutePlan base_plan(
    const ImplType& impl,
    const ParentOrder& parent,
    const FixedCandidateSet& candidates,
    const FixedViews& views,
    const std::uint64_t monotonic_decision_time_ns) noexcept {
    RoutePlan plan;
    plan.parent = parent;
    plan.kernel_state_generation = impl.state_generation;
    plan.candidate_table_generation = impl.candidate_generation;
    plan.risk_generation = impl.configured_risk_generation;
    plan.monotonic_decision_time_ns = monotonic_decision_time_ns;
    plan.next_child_order_id = impl.next_child_order_id;
    plan.next_dispatch_attempt_id = impl.next_dispatch_attempt_id;
    plan.remainder = parent.quantity;
    plan.candidate_pin_count = candidates.count;
    for (std::size_t index = 0U; index < candidates.count; ++index) {
        DataplaneCandidatePin& pin = plan.candidate_pins[index];
        pin.market.venue = candidates.candidates[index].venue;
        const BookSlotView* view = views.by_candidate[index];
        if (view != nullptr) {
            pin.market.adjacency_generation = view->adjacency_generation;
            if (view->has_book) {
                pin.market.book_version = view->book.version();
            }
            pin.feed_epoch = view->feed_epoch;
            pin.source_health_generation = view->source_health_generation;
            pin.tx_credit_generation = view->tx_credit_generation;
            pin.throttle_generation = view->throttle_generation;
            pin.normal_tx_credits = view->normal_tx_credits;
            pin.cancel_reserved_tx_credits =
                view->cancel_reserved_tx_credits;
            pin.throttle_credits = view->throttle_credits;
            pin.adaptive_policy = view->adaptive_policy;
        }
    }
    return plan;
}

template <typename ImplType>
[[nodiscard]] std::uint32_t effective_normal_tx_credits(
    const ImplType& impl,
    const BookSlotView& view) noexcept {
    const VenueSlot* venue = impl.find_venue(view.venue);
    if (venue == nullptr) {
        return 0U;
    }
    if (venue->tx_credit_generation != view.tx_credit_generation) {
        return view.normal_tx_credits;
    }
    if (venue->reported_normal_tx_credits != view.normal_tx_credits ||
        venue->reported_cancel_tx_credits !=
            view.cancel_reserved_tx_credits ||
        venue->reserved_normal_tx_credits > view.normal_tx_credits) {
        return 0U;
    }
    return view.normal_tx_credits - venue->reserved_normal_tx_credits;
}

template <typename ImplType>
[[nodiscard]] std::uint32_t effective_throttle_credits(
    const ImplType& impl,
    const BookSlotView& view) noexcept {
    const VenueSlot* venue = impl.find_venue(view.venue);
    if (venue == nullptr) {
        return 0U;
    }
    if (venue->throttle_generation != view.throttle_generation) {
        return view.throttle_credits;
    }
    if (venue->reported_throttle_credits != view.throttle_credits ||
        venue->reserved_throttle_credits > view.throttle_credits) {
        return 0U;
    }
    return view.throttle_credits - venue->reserved_throttle_credits;
}

template <typename ImplType>
[[nodiscard]] std::optional<CandidateExclusionReason> common_exclusion(
    const ImplType& impl,
    const ParentOrder& parent,
    const NumericCandidate& candidate,
    const BookSlotView* runtime,
    const bool risk_disabled,
    const std::uint64_t monotonic_decision_time_ns) noexcept {
    if (candidate.admin_state != AdminState::Up) {
        return CandidateExclusionReason::AdminDown;
    }
    if (runtime == nullptr) {
        return CandidateExclusionReason::MissingRuntimeState;
    }
    if (runtime->adaptive_policy.applied &&
        !runtime->adaptive_policy.eligible) {
        return CandidateExclusionReason::RiskProhibited;
    }
    if (!runtime->has_book) {
        return CandidateExclusionReason::MissingBook;
    }
    if (!runtime->book.valid()) {
        return CandidateExclusionReason::InvalidBook;
    }
    if (runtime->book.venue != candidate.venue ||
        runtime->book.instrument != parent.instrument) {
        return CandidateExclusionReason::BookIdentityMismatch;
    }
    if (runtime->market_data_state != MarketDataState::Live ||
        runtime->book.feed_state != MarketDataState::Live) {
        return CandidateExclusionReason::MarketDataNotLive;
    }
    if (!runtime->fresh_at(monotonic_decision_time_ns)) {
        return CandidateExclusionReason::StaleBook;
    }
    if (runtime->instrument_state != InstrumentState::Trading ||
        runtime->book.trading_state != InstrumentState::Trading) {
        return CandidateExclusionReason::InstrumentNotTrading;
    }
    if (runtime->order_entry_state != OrderEntryState::Ready) {
        return CandidateExclusionReason::OrderEntryNotReady;
    }
    if (runtime->egress_state != EgressState::Ready) {
        return CandidateExclusionReason::EgressCongested;
    }
    if (effective_normal_tx_credits(impl, *runtime) == 0U ||
        effective_throttle_credits(impl, *runtime) == 0U) {
        return CandidateExclusionReason::EgressCongested;
    }
    if (!runtime->conversion_compatible) {
        return CandidateExclusionReason::ConversionIncompatible;
    }
    if (!candidate.price_conversion.convert_exact(parent.limit_price)) {
        return CandidateExclusionReason::InexactPriceConversion;
    }
    const auto* venue = impl.find_venue(candidate.venue);
    if (!runtime->risk_allowed || risk_disabled || venue == nullptr ||
        !venue->limit.allowed) {
        return CandidateExclusionReason::RiskProhibited;
    }
    return std::nullopt;
}

struct FillSlice final {
    Price price{};
    std::uint64_t quantity{};
};

struct AggressiveCursor final {
    const NumericCandidate* candidate{};
    const BookSlotView* runtime{};
    const md::BookView* book{};
    std::size_t level_index{};
    std::uint64_t cap_remaining{};
    std::uint64_t total{};
    std::size_t selection_order{kInvalidIndex};
    std::uint16_t fill_count{};
    bool selected{};
    bool blocked_by_maximum{};
    bool exhausted_by_limit{};
    bool exhausted_by_cap{};
    bool conversion_failure{};
    std::array<FillSlice, md::kMaxDepthLevels> fills{};
};

[[nodiscard]] bool cursor_precedes(
    const Side side,
    const AggressiveCursor& lhs,
    const AggressiveCursor& rhs) noexcept {
    const md::Level& lhs_level =
        opposite_level(*lhs.book, side, lhs.level_index);
    const md::Level& rhs_level =
        opposite_level(*rhs.book, side, rhs.level_index);
    if (lhs_level.price != rhs_level.price) {
        return price_precedes(side, lhs_level.price, rhs_level.price);
    }
    if (lhs.runtime->adaptive_policy.applied &&
        rhs.runtime->adaptive_policy.applied &&
        lhs.runtime->adaptive_policy.rank !=
            rhs.runtime->adaptive_policy.rank) {
        return lhs.runtime->adaptive_policy.rank <
               rhs.runtime->adaptive_policy.rank;
    }
    if (lhs.candidate->aggressive_priority !=
        rhs.candidate->aggressive_priority) {
        return lhs.candidate->aggressive_priority <
               rhs.candidate->aggressive_priority;
    }
    return lhs.candidate->venue < rhs.candidate->venue;
}

void trim_to_exact_quantity(
    AggressiveCursor& cursor,
    bool& inexact_conversion) noexcept {
    const std::uint64_t denominator =
        cursor.candidate->quantity_conversion.denominator();
    std::uint64_t trim = cursor.total % denominator;
    if (trim == 0U) {
        return;
    }
    inexact_conversion = true;
    cursor.total -= trim;
    for (std::size_t index = cursor.fill_count; index != 0U && trim != 0U;) {
        FillSlice& slice = cursor.fills[--index];
        const std::uint64_t reduction = std::min(slice.quantity, trim);
        slice.quantity -= reduction;
        trim -= reduction;
    }
}

[[nodiscard]] const FillSlice* worst_retained_slice(
    const AggressiveCursor& cursor) noexcept {
    for (std::size_t index = cursor.fill_count; index != 0U;) {
        const FillSlice& slice = cursor.fills[--index];
        if (slice.quantity != 0U) {
            return &slice;
        }
    }
    return nullptr;
}

template <typename ImplType>
[[nodiscard]] RoutePlan aggressive_plan(
    const ImplType& impl,
    const ParentOrder& parent,
    const FixedCandidateSet& candidates,
    const FixedViews& views,
    const std::array<bool, kMaximumCandidatesPerInstrument>&
        risk_disabled,
    const std::uint64_t monotonic_decision_time_ns) noexcept {
    RoutePlan plan = base_plan(
        impl, parent, candidates, views, monotonic_decision_time_ns);
    std::array<AggressiveCursor, kMaximumCandidatesPerInstrument> cursors{};
    std::uint16_t cursor_count{};

    for (std::size_t index = 0U; index < candidates.count; ++index) {
        const NumericCandidate& candidate = candidates.candidates[index];
        if (!candidate.capabilities.aggressive_ioc) {
            exclude_once(
                plan,
                candidate.venue,
                CandidateExclusionReason::UnsupportedIntent);
            continue;
        }
        const BookSlotView* runtime = views.by_candidate[index];
        if (const auto exclusion = common_exclusion(
                impl,
                parent,
                candidate,
                runtime,
                risk_disabled[index],
                monotonic_decision_time_ns)) {
            exclude_once(plan, candidate.venue, *exclusion);
            continue;
        }
        plan.observed_truncated_depth =
            plan.observed_truncated_depth || runtime->book.depth_truncated;
        AggressiveCursor& cursor = cursors[cursor_count++];
        cursor.candidate = &candidate;
        cursor.runtime = runtime;
        cursor.book = &runtime->book;
        cursor.cap_remaining = candidate.allocation_cap.units;
    }

    std::uint64_t remaining = parent.quantity.units;
    std::size_t selected_venues{};
    bool maximum_blocked{};
    bool limit_blocked{};
    bool cap_blocked{};
    bool inexact_conversion{};

    while (remaining != 0U) {
        AggressiveCursor* best = nullptr;
        for (std::size_t index = 0U; index < cursor_count; ++index) {
            AggressiveCursor& cursor = cursors[index];
            if (cursor.cap_remaining == 0U || cursor.blocked_by_maximum ||
                cursor.conversion_failure) {
                continue;
            }
            if (cursor.level_index >=
                opposite_level_count(*cursor.book, parent.side)) {
                continue;
            }
            const md::Level& level = opposite_level(
                *cursor.book,
                parent.side,
                cursor.level_index);
            if (!price_is_executable(
                    parent.side,
                    level.price,
                    parent.limit_price)) {
                cursor.exhausted_by_limit = true;
                limit_blocked = true;
                continue;
            }
            if (!cursor.candidate->price_conversion.convert_exact(level.price)) {
                cursor.conversion_failure = true;
                inexact_conversion = true;
                exclude_once(
                    plan,
                    cursor.candidate->venue,
                    CandidateExclusionReason::InexactPriceConversion);
                continue;
            }
            if (!cursor.selected &&
                selected_venues >= impl.maximum_aggressive_venues) {
                cursor.blocked_by_maximum = true;
                maximum_blocked = true;
                exclude_once(
                    plan,
                    cursor.candidate->venue,
                    CandidateExclusionReason::MaximumVenueCount);
                continue;
            }
            if (best == nullptr ||
                cursor_precedes(parent.side, cursor, *best)) {
                best = &cursor;
            }
        }
        if (best == nullptr) {
            break;
        }
        if (!best->selected) {
            best->selected = true;
            best->selection_order = selected_venues++;
        }
        const md::Level& level = opposite_level(
            *best->book,
            parent.side,
            best->level_index);
        const std::uint64_t take = std::min(
            {level.quantity.units, remaining, best->cap_remaining});
        best->fills[best->fill_count++] = FillSlice{level.price, take};
        best->total += take;
        best->cap_remaining -= take;
        remaining -= take;
        ++best->level_index;
        if (best->cap_remaining == 0U && remaining != 0U) {
            best->exhausted_by_cap = true;
            cap_blocked = true;
        }
    }

    for (std::size_t index = 0U; index < cursor_count; ++index) {
        AggressiveCursor& cursor = cursors[index];
        if (!cursor.selected &&
            cursor.level_index >=
                opposite_level_count(*cursor.book, parent.side)) {
            exclude_once(
                plan,
                cursor.candidate->venue,
                CandidateExclusionReason::NoExecutableDepth);
        }
        trim_to_exact_quantity(cursor, inexact_conversion);
    }

    std::uint32_t allocation_order{};
    for (std::size_t order = 0U; order < selected_venues; ++order) {
        AggressiveCursor* cursor = nullptr;
        for (std::size_t index = 0U; index < cursor_count; ++index) {
            if (cursors[index].selection_order == order) {
                cursor = &cursors[index];
                break;
            }
        }
        if (cursor == nullptr) {
            continue;
        }
        if (cursor->total == 0U) {
            exclude_once(
                plan,
                cursor->candidate->venue,
                CandidateExclusionReason::InexactQuantityConversion);
            continue;
        }
        const FillSlice* worst = worst_retained_slice(*cursor);
        const Quantity canonical_quantity{cursor->total};
        const auto venue_quantity =
            cursor->candidate->quantity_conversion.convert_exact(
                canonical_quantity);
        const auto venue_price = worst == nullptr ? std::optional<Price>{} :
            cursor->candidate->price_conversion.convert_exact(worst->price);
        if (!venue_quantity || !venue_price) {
            inexact_conversion = true;
            exclude_once(
                plan,
                cursor->candidate->venue,
                !venue_quantity ?
                    CandidateExclusionReason::InexactQuantityConversion :
                    CandidateExclusionReason::InexactPriceConversion);
            continue;
        }
        plan.allocations[plan.allocation_count++] = ChildAllocation{
            cursor->candidate->venue,
            canonical_quantity,
            worst->price,
            *venue_quantity,
            *venue_price,
            allocation_order++,
            cursor->runtime->adjacency_generation,
            cursor->book->version(),
        };
        plan.allocated.units += canonical_quantity.units;
    }

    plan.remainder = Quantity{parent.quantity.units - plan.allocated.units};
    if (plan.allocation_count == 0U) {
        plan.reject_reason = cursor_count == 0U ?
            RouteRejectReason::NoEligibleCandidate :
            RouteRejectReason::NoExecutableLiquidity;
    }
    if (!plan.remainder) {
        plan.remainder_reason = RemainderReason::None;
    } else if (inexact_conversion) {
        plan.remainder_reason = RemainderReason::InexactConversion;
    } else if (maximum_blocked) {
        plan.remainder_reason = RemainderReason::MaximumVenueCount;
    } else if (cap_blocked) {
        plan.remainder_reason = RemainderReason::VenueAllocationCaps;
    } else if (limit_blocked) {
        plan.remainder_reason = RemainderReason::ParentLimitReached;
    } else if (plan.observed_truncated_depth) {
        plan.remainder_reason = RemainderReason::TruncatedDepthUnknown;
    } else if (cursor_count == 0U) {
        plan.remainder_reason = RemainderReason::NoEligibleCandidate;
    } else {
        plan.remainder_reason = RemainderReason::InsufficientDisplayedDepth;
    }
    return plan;
}

template <typename ImplType>
[[nodiscard]] RoutePlan passive_plan(
    const ImplType& impl,
    const ParentOrder& parent,
    const FixedCandidateSet& candidates,
    const FixedViews& views,
    const std::array<bool, kMaximumCandidatesPerInstrument>&
        risk_disabled,
    const std::uint64_t monotonic_decision_time_ns) noexcept {
    RoutePlan plan = base_plan(
        impl, parent, candidates, views, monotonic_decision_time_ns);
    std::array<std::size_t, kMaximumCandidatesPerInstrument> common_eligible{};
    std::uint16_t common_count{};
    bool marketable{};

    for (std::size_t index = 0U; index < candidates.count; ++index) {
        const NumericCandidate& candidate = candidates.candidates[index];
        const BookSlotView* runtime = views.by_candidate[index];
        if (const auto exclusion = common_exclusion(
                impl,
                parent,
                candidate,
                runtime,
                risk_disabled[index],
                monotonic_decision_time_ns)) {
            exclude_once(plan, candidate.venue, *exclusion);
            continue;
        }
        plan.observed_truncated_depth =
            plan.observed_truncated_depth || runtime->book.depth_truncated;
        common_eligible[common_count++] = index;
        const md::BookView& book = runtime->book;
        if (parent.side == Side::Buy && book.ask_count != 0U &&
            book.asks[0].price <= parent.limit_price) {
            marketable = true;
        }
        if (parent.side == Side::Sell && book.bid_count != 0U &&
            book.bids[0].price >= parent.limit_price) {
            marketable = true;
        }
    }

    if (marketable) {
        plan.reject_reason = RouteRejectReason::PassiveMarketable;
        plan.remainder_reason = RemainderReason::PassiveFullQuantityUnavailable;
        return plan;
    }

    std::size_t selected = kInvalidIndex;
    for (std::size_t eligible_index = 0U;
         eligible_index < common_count;
         ++eligible_index) {
        const std::size_t index = common_eligible[eligible_index];
        const NumericCandidate& candidate = candidates.candidates[index];
        if (!candidate.capabilities.passive_gtc) {
            exclude_once(
                plan,
                candidate.venue,
                CandidateExclusionReason::UnsupportedIntent);
            continue;
        }
        if (candidate.allocation_cap < parent.quantity) {
            exclude_once(
                plan,
                candidate.venue,
                CandidateExclusionReason::AllocationCapTooSmall);
            continue;
        }
        if (!candidate.quantity_conversion.convert_exact(parent.quantity)) {
            exclude_once(
                plan,
                candidate.venue,
                CandidateExclusionReason::InexactQuantityConversion);
            continue;
        }
        if (selected == kInvalidIndex) {
            selected = index;
            continue;
        }
        const NumericCandidate& incumbent = candidates.candidates[selected];
        const BookSlotView& candidate_view = *views.by_candidate[index];
        const BookSlotView& incumbent_view = *views.by_candidate[selected];
        if (candidate_view.adaptive_policy.applied &&
            incumbent_view.adaptive_policy.applied &&
            candidate_view.adaptive_policy.rank !=
                incumbent_view.adaptive_policy.rank) {
            if (candidate_view.adaptive_policy.rank <
                incumbent_view.adaptive_policy.rank) {
                selected = index;
            }
        } else if (std::tie(
                candidate.passive_priority,
                candidate.configured_latency_ns,
                candidate.venue) <
            std::tie(
                incumbent.passive_priority,
                incumbent.configured_latency_ns,
                incumbent.venue)) {
            selected = index;
        }
    }

    if (selected == kInvalidIndex) {
        plan.reject_reason = common_count == 0U ?
            RouteRejectReason::NoEligibleCandidate :
            RouteRejectReason::PassiveFullQuantityUnavailable;
        plan.remainder_reason = common_count == 0U ?
            RemainderReason::NoEligibleCandidate :
            RemainderReason::PassiveFullQuantityUnavailable;
        return plan;
    }

    const NumericCandidate& candidate = candidates.candidates[selected];
    const BookSlotView& runtime = *views.by_candidate[selected];
    const auto venue_quantity =
        candidate.quantity_conversion.convert_exact(parent.quantity);
    const auto venue_price =
        candidate.price_conversion.convert_exact(parent.limit_price);
    if (!venue_quantity || !venue_price) {
        plan.reject_reason = RouteRejectReason::PassiveFullQuantityUnavailable;
        plan.remainder_reason = RemainderReason::InexactConversion;
        return plan;
    }
    plan.allocations[0] = ChildAllocation{
        candidate.venue,
        parent.quantity,
        parent.limit_price,
        *venue_quantity,
        *venue_price,
        0U,
        runtime.adjacency_generation,
        runtime.book.version(),
    };
    plan.allocation_count = 1U;
    plan.allocated = parent.quantity;
    plan.remainder = Quantity{};
    plan.remainder_reason = RemainderReason::None;
    return plan;
}

template <typename ImplType>
[[nodiscard]] bool proposal_exceeds_risk(
    const ImplType& impl,
    const ParentOrder& parent,
    const RoutePlan& plan,
    VenueId& prohibited_venue) noexcept {
    const InstrumentSlot* instrument = impl.find_instrument(parent.instrument);
    if (instrument == nullptr) {
        prohibited_venue = plan.allocation_count == 0U ? VenueId{} :
            plan.allocations[0].venue;
        return true;
    }
    if (plan.allocation_count >
        instrument->limit.maximum_open_children -
            std::min(
                instrument->limit.maximum_open_children,
                instrument->open_children)) {
        prohibited_venue = plan.allocation_count == 0U ? VenueId{} :
            plan.allocations[plan.allocation_count - 1U].venue;
        return true;
    }

    Quantity instrument_total = instrument->outstanding;
    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        const ChildAllocation& allocation = plan.allocations[index];
        if (allocation.quantity > instrument->limit.maximum_child_quantity) {
            prohibited_venue = allocation.venue;
            return true;
        }
        const auto notional = checked_notional(
            allocation.limit_price,
            allocation.quantity);
        if (!notional || *notional > instrument->limit.maximum_child_notional) {
            prohibited_venue = allocation.venue;
            return true;
        }
        const auto next_instrument = checked_add(
            instrument_total,
            allocation.quantity);
        if (!next_instrument ||
            *next_instrument > instrument->limit.maximum_gross_outstanding) {
            prohibited_venue = allocation.venue;
            return true;
        }
        instrument_total = *next_instrument;

        const VenueSlot* venue = impl.find_venue(allocation.venue);
        if (venue == nullptr || !venue->limit.allowed) {
            prohibited_venue = allocation.venue;
            return true;
        }
        const auto next_venue = checked_add(
            venue->outstanding,
            allocation.quantity);
        if (!next_venue || *next_venue > venue->limit.maximum_outstanding) {
            prohibited_venue = allocation.venue;
            return true;
        }
    }
    return false;
}

template <typename ImplType>
[[nodiscard]] CommandError validate_parent(
    const ImplType& impl,
    const ParentOrder& parent) noexcept {
    if (!parent.id || !parent.instrument || !parent.quantity ||
        parent.limit_price.units <= 0 || !valid_side(parent.side) ||
        !valid_intent(parent.intent)) {
        return CommandError::InvalidCommand;
    }
    if (!impl.routing_enabled) {
        return CommandError::RoutingDisabled;
    }
    if (impl.kill_switch) {
        return CommandError::KillSwitchActive;
    }
    if (impl.completed_index.find(parent.id) ||
        (impl.parent_slot(parent.id) != kInvalidIndex && !impl.replacing(parent))) {
        return CommandError::ConflictingParentId;
    }
    const InstrumentSlot* instrument = impl.find_instrument(parent.instrument);
    if (instrument == nullptr || !instrument->limit.allowed) {
        return CommandError::InstrumentProhibited;
    }
    if (parent.quantity > instrument->limit.maximum_parent_quantity) {
        return CommandError::ParentQuantityLimit;
    }
    const auto notional = checked_notional(parent.limit_price, parent.quantity);
    if (!notional || *notional > instrument->limit.maximum_parent_notional) {
        return CommandError::ParentNotionalLimit;
    }
    if (parent.limit_price < instrument->limit.minimum_price ||
        parent.limit_price > instrument->limit.maximum_price) {
        return CommandError::PriceCollar;
    }
    if (instrument->open_parents >=
        instrument->limit.maximum_open_parents) {
        return CommandError::OpenParentLimit;
    }
    return CommandError::None;
}

[[nodiscard]] DataplaneCandidatePin current_pin(
    const NumericCandidate& candidate,
    const BookSlotView* view) noexcept {
    DataplaneCandidatePin pin;
    pin.market.venue = candidate.venue;
    if (view != nullptr) {
        pin.market.adjacency_generation = view->adjacency_generation;
        if (view->has_book) {
            pin.market.book_version = view->book.version();
        }
        pin.feed_epoch = view->feed_epoch;
        pin.source_health_generation = view->source_health_generation;
        pin.tx_credit_generation = view->tx_credit_generation;
        pin.throttle_generation = view->throttle_generation;
        pin.normal_tx_credits = view->normal_tx_credits;
        pin.cancel_reserved_tx_credits = view->cancel_reserved_tx_credits;
        pin.throttle_credits = view->throttle_credits;
        pin.adaptive_policy = view->adaptive_policy;
    }
    return pin;
}

void put_big_endian(
    std::array<std::byte, kInlineWireIdentityBytes>& output,
    const std::size_t offset,
    const std::uint64_t value) noexcept {
    for (std::size_t index = 0U; index < 8U; ++index) {
        const auto shift = static_cast<unsigned>((7U - index) * 8U);
        output[offset + index] = static_cast<std::byte>(value >> shift);
    }
}

[[nodiscard]] InlineWireIdentity make_wire_identity(
    const ParentOrderId parent,
    const ChildOrderId child,
    const std::uint64_t attempt) noexcept {
    InlineWireIdentity output;
    output.size = static_cast<std::uint8_t>(output.bytes.size());
    output.bytes[0] = std::byte{'S'};
    output.bytes[1] = std::byte{'R'};
    output.bytes[2] = std::byte{'X'};
    output.bytes[3] = std::byte{1U};
    put_big_endian(output.bytes, 4U, parent.value());
    put_big_endian(output.bytes, 12U, child.value());
    put_big_endian(output.bytes, 20U, attempt);
    const std::uint64_t checksum = mix_id(
        parent.value() ^ child.value() ^ attempt);
    for (std::size_t index = 0U; index < 4U; ++index) {
        const auto shift = static_cast<unsigned>((3U - index) * 8U);
        output.bytes[28U + index] = static_cast<std::byte>(checksum >> shift);
    }
    return output;
}

template <typename ImplType>
[[nodiscard]] WireIdentityPlanStatus assign_planned_children(
    const ImplType& impl,
    const FixedCandidateSet& candidates,
    const FixedViews& views,
    RoutePlan& plan) noexcept {
    const std::uint64_t count = plan.allocation_count;
    if (count == 0U || impl.next_child_order_id == 0U ||
        impl.next_dispatch_attempt_id == 0U ||
        impl.state_generation == std::numeric_limits<std::uint64_t>::max() ||
        count >
            std::numeric_limits<std::uint64_t>::max() -
                impl.next_child_order_id ||
        count >
            std::numeric_limits<std::uint64_t>::max() -
                impl.next_dispatch_attempt_id) {
        return WireIdentityPlanStatus::IdentifierExhausted;
    }
    plan.next_child_order_id = impl.next_child_order_id;
    plan.next_dispatch_attempt_id = impl.next_dispatch_attempt_id;
    for (std::size_t index = 0U; index < plan.allocation_count; ++index) {
        const ChildAllocation& allocation = plan.allocations[index];
        const BookSlotView* view = nullptr;
        for (std::size_t candidate_index = 0U;
             candidate_index < candidates.count;
             ++candidate_index) {
            if (candidates.candidates[candidate_index].venue ==
                allocation.venue) {
                view = views.by_candidate[candidate_index];
                break;
            }
        }
        if (view == nullptr) {
            return WireIdentityPlanStatus::InvalidInput;
        }
        const ChildOrderId child{impl.next_child_order_id + index};
        const std::uint64_t attempt =
            impl.next_dispatch_attempt_id + index;
        PlannedChild& planned = plan.planned_children[index];
        planned.child_order_id = child;
        planned.dispatch_attempt_id = attempt;
        planned.ownership_generation = impl.state_generation + 1U;
        planned.tx_credit_generation = view->tx_credit_generation;
        planned.throttle_generation = view->throttle_generation;
        planned.normal_tx_credit_delta = 1U;
        planned.cancel_tx_credit_delta = 0U;
        planned.throttle_credit_delta = 1U;
        if (impl.wire_identity_mode == WireIdentityMode::ReferenceGeneric) {
            planned.venue_session_id = 1U;
            planned.venue_session_epoch = 1U;
            planned.wire_identity =
                make_wire_identity(plan.parent.id, child, attempt);
        } else {
            const WireIdentityPlannerBinding* const binding =
                impl.find_wire_identity_planner(allocation.venue);
            if (binding == nullptr) {
                return WireIdentityPlanStatus::MissingPlanner;
            }
            planned.venue_session_id = binding->venue_session_id;
            planned.venue_session_epoch = binding->venue_session_epoch;
            const WireIdentityPlanRequest request{
                allocation.venue,
                child,
                attempt,
                binding->venue_session_id,
                binding->venue_session_epoch,
                plan.parent.id,
                impl.replacing(plan.parent) ? impl.parents[impl.parent_slot(plan.parent.id)].live.revision : 1,
                binding->context,
                1U,
            };
            const WireIdentityPlanStatus planned_status =
                binding->planner(request, planned.wire_identity);
            if (planned_status != WireIdentityPlanStatus::Planned) {
                return planned_status;
            }
            if (binding->cancel_planner) {
                const auto status = binding->cancel_planner(request, planned.cancel_wire);
                if (status != WireIdentityPlanStatus::Planned) return status;
                if (!planned.cancel_wire.size || planned.cancel_wire.size > planned.cancel_wire.bytes.size())
                    return WireIdentityPlanStatus::InvalidOutput;
            }
        }
        if (planned.wire_identity.size == 0U ||
            planned.wire_identity.size > planned.wire_identity.bytes.size()) {
            return WireIdentityPlanStatus::InvalidOutput;
        }
        const auto key = [&](const InlineWireIdentity& id) {
            return make_wire_identity_key(allocation.venue, planned.venue_session_id, planned.venue_session_epoch, id);
        };
        const auto new_key = key(planned.wire_identity);
        const auto cancel_key = planned.cancel_wire.size ? key(planned.cancel_wire) : WireIdentityKey{};
        if (impl.identities.find(new_key) || (cancel_key && (new_key == cancel_key || impl.identities.find(cancel_key))))
            return WireIdentityPlanStatus::InvalidOutput;
        // A plan contains at most one child per venue. Compare any same-session
        // peers as well, so future split-child algorithms retain the identity contract.
        for (std::size_t prior = 0; prior < index; ++prior) {
            const auto& peer = plan.planned_children[prior];
            if (plan.allocations[prior].venue != allocation.venue || peer.venue_session_id != planned.venue_session_id ||
                peer.venue_session_epoch != planned.venue_session_epoch) continue;
            const auto peer_new = key(peer.wire_identity);
            const auto peer_cancel = peer.cancel_wire.size ? key(peer.cancel_wire) : WireIdentityKey{};
            if (new_key == peer_new || new_key == peer_cancel ||
                (cancel_key && (cancel_key == peer_new || cancel_key == peer_cancel)))
                return WireIdentityPlanStatus::InvalidOutput;
        }
    }
    return WireIdentityPlanStatus::Planned;
}

}  // namespace

RouteKernel::RouteKernel(
    const CoreConfiguration& configuration,
    const CandidateTable& candidates,
    const WireIdentityMode wire_identity_mode,
    const std::span<const WireIdentityPlannerBinding> wire_identity_planners)
    : impl_(std::make_unique<Impl>(
          configuration,
          candidates,
          wire_identity_mode,
          wire_identity_planners, configuration.capacities)) {}

RouteKernel::~RouteKernel() = default;
RouteKernel::RouteKernel(RouteKernel&&) noexcept = default;
RouteKernel& RouteKernel::operator=(RouteKernel&&) noexcept = default;

PlanResult RouteKernel::plan(
    const ParentOrder& parent,
    const std::span<const BookSlotView> views,
    const std::uint64_t monotonic_decision_time_ns) const noexcept {
    PlanResult result;
    if (!impl_) {
        result.status = PlanStatus::InvalidInput;
        return result;
    }
    if (impl_->recovery_only) {
        result.status = PlanStatus::RecoveryOnly;
        return result;
    }
    result.plan.parent = parent;
    result.plan.kernel_state_generation = impl_->state_generation;
    result.plan.candidate_table_generation = impl_->candidate_generation;
    result.plan.risk_generation = impl_->configured_risk_generation;
    result.plan.monotonic_decision_time_ns = monotonic_decision_time_ns;
    result.plan.next_child_order_id = impl_->next_child_order_id;
    result.plan.next_dispatch_attempt_id =
        impl_->next_dispatch_attempt_id;
    result.plan.remainder = parent.quantity;

    if (monotonic_decision_time_ns == 0U) {
        result.status = PlanStatus::InvalidInput;
        return result;
    }

    result.hard_error = validate_parent(*impl_, parent);
    if (result.hard_error != CommandError::None) {
        result.status = PlanStatus::HardRejected;
        return result;
    }
    if (impl_->find_instrument(parent.instrument)->algorithm == RoutingAlgorithm::Unassigned) {
        result.status = PlanStatus::HardRejected;
        result.hard_error = CommandError::AlgorithmUnassigned;
        result.plan.reject_reason = RouteRejectReason::AlgorithmUnassigned;
        result.plan.remainder_reason = RemainderReason::NoEligibleCandidate;
        return result;
    }
    bool duplicate = false;
    if (impl_->insertion_slot(parent.id, duplicate) == kInvalidIndex ||
        impl_->active_parents >= impl_->parents.size()) {
        result.status = PlanStatus::CapacityExceeded;
        result.hard_error = CommandError::IngressSaturated;
        return result;
    }

    const FixedCandidateSet* candidates =
        impl_->find_candidates(parent.instrument);
    if (candidates == nullptr) {
        result.plan.reject_reason = RouteRejectReason::InstrumentNotConfigured;
        result.plan.remainder_reason = RemainderReason::NoEligibleCandidate;
        result.status = PlanStatus::RouteRejected;
        return result;
    }
    FixedViews fixed_views;
    if (!map_views(*candidates, parent.instrument, views, fixed_views)) {
        result.status = PlanStatus::InvalidInput;
        return result;
    }
    const AdaptiveOverlaySetStatus adaptive_status =
        validate_adaptive_overlays(
            *impl_,
            parent,
            *candidates,
            fixed_views,
            monotonic_decision_time_ns);
    if (adaptive_status == AdaptiveOverlaySetStatus::Invalid) {
        result.plan.reject_reason = RouteRejectReason::NoEligibleCandidate;
        result.plan.remainder_reason = RemainderReason::NoEligibleCandidate;
        result.status = PlanStatus::AdaptivePolicyRejected;
        return result;
    }

    std::array<bool, kMaximumCandidatesPerInstrument> risk_disabled{};
    for (std::size_t attempt = 0U; attempt <= candidates->count; ++attempt) {
        result.plan = parent.intent == RoutingIntent::AggressiveIOC ?
            aggressive_plan(
                *impl_,
                parent,
                *candidates,
                fixed_views,
                risk_disabled,
                monotonic_decision_time_ns) :
            passive_plan(
                *impl_,
                parent,
                *candidates,
                fixed_views,
                risk_disabled,
                monotonic_decision_time_ns);
        if (!result.plan.accepted()) {
            result.status = PlanStatus::RouteRejected;
            return result;
        }
        VenueId prohibited_venue;
        if (!proposal_exceeds_risk(
                *impl_, parent, result.plan, prohibited_venue)) {
            const auto required_keys = Impl::required_execution_keys_for_plan(result.plan);
            if (!required_keys || *required_keys > impl_->unreserved_execution_slots()) {
                result.status = PlanStatus::CapacityExceeded;
                result.hard_error = CommandError::IngressSaturated;
                result.execution_capacity_exceeded = true;
                return result;
            }
            result.wire_identity_status = assign_planned_children(
                *impl_, *candidates, fixed_views, result.plan);
            if (result.wire_identity_status ==
                WireIdentityPlanStatus::IdentifierExhausted) {
                result.status = PlanStatus::IdentifierExhausted;
                return result;
            }
            if (result.wire_identity_status !=
                WireIdentityPlanStatus::Planned) {
                result.status = PlanStatus::WireIdentityRejected;
                return result;
            }
            result.status = PlanStatus::Planned;
            return result;
        }

        bool disabled{};
        if (prohibited_venue) {
            for (std::size_t index = 0U; index < candidates->count; ++index) {
                if (candidates->candidates[index].venue == prohibited_venue &&
                    !risk_disabled[index]) {
                    risk_disabled[index] = true;
                    disabled = true;
                    break;
                }
            }
        }
        if (!disabled) {
            for (std::size_t index = 0U; index < candidates->count; ++index) {
                risk_disabled[index] = true;
            }
        }
    }
    result.status = PlanStatus::RouteRejected;
    return result;
}

CommitResult RouteKernel::commit(
    const RoutePlan& proposed,
    const std::span<const BookSlotView> current_views,
    const std::uint64_t monotonic_commit_time_ns) noexcept {
    CommitResult result;
    result.kernel_state_generation = impl_ ? impl_->state_generation : 0U;
    if (!impl_ || !proposed.accepted()) {
        result.status = CommitStatus::PlanNotAccepted;
        return result;
    }
    if (impl_->recovery_only) {
        result.status = CommitStatus::RecoveryOnly;
        return result;
    }
    if (proposed.monotonic_decision_time_ns == 0U ||
        monotonic_commit_time_ns < proposed.monotonic_decision_time_ns ||
        proposed.next_child_order_id != impl_->next_child_order_id ||
        proposed.next_dispatch_attempt_id !=
            impl_->next_dispatch_attempt_id) {
        result.status = CommitStatus::StalePlan;
        return result;
    }
    if (impl_->account_limits && proposed.allocated) {
        const auto reserved = impl_->account_limits->active_parent(proposed.parent.id);
        if (!reserved.found || reserved.instrument != proposed.parent.instrument ||
            reserved.limit_price != proposed.parent.limit_price || reserved.remaining_quantity != proposed.allocated) {
            result.status = CommitStatus::RiskViolation;
            return result;
        }
    }
    if (proposed.candidate_table_generation != impl_->candidate_generation) {
        result.status = CommitStatus::CandidateGenerationMismatch;
        return result;
    }
    if (proposed.risk_generation != impl_->configured_risk_generation) {
        result.status = CommitStatus::RiskGenerationMismatch;
        return result;
    }
    if (proposed.kernel_state_generation != impl_->state_generation) {
        result.status = CommitStatus::StalePlan;
        return result;
    }
    const bool replacing = impl_->replacing(proposed.parent);
    if (impl_->parent_slot(proposed.parent.id) != kInvalidIndex && !replacing) {
        result.status = CommitStatus::DuplicateParent;
        return result;
    }
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        result.status = CommitStatus::GenerationExhausted;
        return result;
    }

    const FixedCandidateSet* candidates =
        impl_->find_candidates(proposed.parent.instrument);
    if (candidates == nullptr ||
        proposed.candidate_pin_count != candidates->count ||
        proposed.allocation_count == 0U ||
        proposed.allocation_count > candidates->count ||
        proposed.exclusion_count > candidates->count) {
        result.status = CommitStatus::InvalidPlan;
        return result;
    }
    FixedViews fixed_views;
    if (!map_views(
            *candidates,
            proposed.parent.instrument,
            current_views,
            fixed_views)) {
        result.status = CommitStatus::StaleMarketView;
        return result;
    }
    for (std::size_t index = 0U; index < candidates->count; ++index) {
        if (proposed.candidate_pins[index].market.venue !=
            candidates->candidates[index].venue) {
            result.status = CommitStatus::InvalidPlan;
            return result;
        }
        const DataplaneCandidatePin observed = current_pin(
            candidates->candidates[index], fixed_views.by_candidate[index]);
        if (proposed.candidate_pins[index].adaptive_policy !=
            observed.adaptive_policy) {
            result.status = CommitStatus::AdaptivePolicyMismatch;
            return result;
        }
        if (!same_pin(proposed.candidate_pins[index], observed)) {
            result.status = CommitStatus::StaleMarketView;
            return result;
        }
    }

    const PlanResult expected = plan(
        proposed.parent,
        current_views,
        monotonic_commit_time_ns);
    if (!expected.accepted()) {
        if (expected.status == PlanStatus::WireIdentityRejected) {
            result.status = CommitStatus::WireIdentityMismatch;
        } else if (expected.hard_error == CommandError::ConflictingParentId) {
            result.status = CommitStatus::DuplicateParent;
        } else if (expected.hard_error != CommandError::None) {
            result.status = CommitStatus::RiskViolation;
        } else {
            result.status = CommitStatus::StaleMarketView;
        }
        return result;
    }
    if (!equivalent_plan(proposed, expected.plan)) {
        result.status = equivalent_wire_ownership(proposed, expected.plan)
            ? CommitStatus::InvalidPlan
            : CommitStatus::WireIdentityMismatch;
        return result;
    }

    VenueId prohibited;
    if (proposal_exceeds_risk(
            *impl_, proposed.parent, proposed, prohibited)) {
        result.status = CommitStatus::RiskViolation;
        return result;
    }
    for (std::size_t index = 0U; index < proposed.allocation_count; ++index) {
        const ChildAllocation& allocation = proposed.allocations[index];
        const PlannedChild& child = proposed.planned_children[index];
        const BookSlotView* view = nullptr;
        for (std::size_t candidate_index = 0U;
             candidate_index < candidates->count;
             ++candidate_index) {
            if (candidates->candidates[candidate_index].venue ==
                allocation.venue) {
                view = fixed_views.by_candidate[candidate_index];
                break;
            }
        }
        if (view == nullptr || child.cancel_tx_credit_delta != 0U ||
            child.normal_tx_credit_delta != 1U ||
            child.throttle_credit_delta != 1U ||
            child.tx_credit_generation != view->tx_credit_generation ||
            child.throttle_generation != view->throttle_generation ||
            effective_normal_tx_credits(*impl_, *view) <
                child.normal_tx_credit_delta ||
            effective_throttle_credits(*impl_, *view) <
                child.throttle_credit_delta) {
            result.status = CommitStatus::CapacityViolation;
            return result;
        }
    }
    bool duplicate{};
    const std::size_t parent_slot =
        impl_->insertion_slot(proposed.parent.id, duplicate);
    if (duplicate && !replacing) {
        result.status = CommitStatus::DuplicateParent;
        return result;
    }
    if (parent_slot == kInvalidIndex ||
        (replacing && impl_->parents[parent_slot].child_count >
            impl_->archived.capacity() - impl_->archived.size()) ||
        impl_->active_parents >= impl_->parents.size()) {
        result.status = CommitStatus::ReservationCapacityExceeded;
        return result;
    }
    const auto required_execution_keys = Impl::required_execution_keys_for_plan(proposed);
    if (!required_execution_keys ||
        *required_execution_keys > impl_->unreserved_execution_slots()) {
        ++impl_->execution_capacity_refusals;
        result.status = CommitStatus::ReservationCapacityExceeded;
        return result;
    }
    const auto instrument_index =
        impl_->instrument_index.find(proposed.parent.instrument);
    if (!instrument_index ||
        *instrument_index > std::numeric_limits<std::uint16_t>::max()) {
        result.status = CommitStatus::RiskViolation;
        return result;
    }

    Impl::ParentReservation record;
    record.state = Impl::ParentSlotState::Occupied;
    record.parent = proposed.parent.id;
    if (replacing) record.live = impl_->parents[parent_slot].live;
    else {
        record.live.original = proposed.parent;
        record.live.requested_total = proposed.parent.quantity;
    }
    record.live.current = proposed.parent;
    record.live.state = ParentState::Active;
    record.live.remainder = proposed.remainder;
    record.live.pending_replace.reset();
    record.instrument_index = static_cast<std::uint16_t>(*instrument_index);
    record.child_count = proposed.allocation_count;
    for (std::size_t index = 0U; index < proposed.allocation_count; ++index) {
        const ChildAllocation& allocation = proposed.allocations[index];
        const auto venue_index = impl_->venue_index.find(allocation.venue);
        if (!venue_index ||
            *venue_index > std::numeric_limits<std::uint16_t>::max()) {
            result.status = CommitStatus::RiskViolation;
            return result;
        }
        Impl::Reservation& child = record.children[index];
        child.parent = record.parent;
        child.parent_revision = record.live.revision;
        child.ordered = allocation.quantity;
        child.venue_ordered = allocation.venue_quantity;
        child.limit_price = allocation.limit_price;
        child.venue_limit_price = allocation.venue_limit_price;
        const auto& set = impl_->candidate_sets[*impl_->candidate_set_index.find(proposed.parent.instrument)];
        for (std::size_t j = 0; j < set.count; ++j) {
            if (set.candidates[j].venue != allocation.venue) continue;
            child.price_conversion = set.candidates[j].price_conversion;
            child.quantity_conversion = set.candidates[j].quantity_conversion;
            break;
        }
        child.child = proposed.planned_children[index].child_order_id;
        child.dispatch_attempt_id =
            proposed.planned_children[index].dispatch_attempt_id;
        child.last_dispatch_attempt_id = child.dispatch_attempt_id;
        child.venue = allocation.venue;
        child.venue_session_id =
            proposed.planned_children[index].venue_session_id;
        child.venue_session_epoch =
            proposed.planned_children[index].venue_session_epoch;
        child.ownership_generation =
            proposed.planned_children[index].ownership_generation;
        child.wire_identity = proposed.planned_children[index].wire_identity;
        child.cancel_wire = proposed.planned_children[index].cancel_wire;
        child.cancel_attempt_ordinal = child.cancel_wire.size != 0U ? 1U : 0U;
        child.wire_identity_key = make_wire_identity_key(
            allocation.venue,
            child.venue_session_id,
            child.venue_session_epoch,
            child.wire_identity);
        child.quantity = allocation.quantity;
        child.venue_index = static_cast<std::uint16_t>(*venue_index);
        child.tx_credit_generation =
            proposed.planned_children[index].tx_credit_generation;
        child.throttle_generation =
            proposed.planned_children[index].throttle_generation;
        child.normal_tx_credit_delta =
            proposed.planned_children[index].normal_tx_credit_delta;
        child.cancel_tx_credit_delta =
            proposed.planned_children[index].cancel_tx_credit_delta;
        child.throttle_credit_delta =
            proposed.planned_children[index].throttle_credit_delta;
        child.reserved_ack_credits = 1U;
        child.reserved_fill_credits = child.venue_ordered.units;
        child.reserved_terminal_credits = 1U;
    }

    for (std::size_t index{}; index < record.child_count; ++index) {
        if (impl_->child_index.find(record.children[index].child) ||
            impl_->wire_identity_index.find(
                record.children[index].wire_identity_key)) {
            result.status = CommitStatus::ReservationCapacityExceeded;
            return result;
        }
    }
    std::size_t inserted_children{};
    for (std::size_t index{}; index < record.child_count; ++index) {
        const std::size_t location =
            parent_slot * kMaximumCandidatesPerInstrument + index;
        if (!impl_->child_index.insert(record.children[index].child, location) ||
            !impl_->wire_identity_index.insert(
                record.children[index].wire_identity_key, location)) {
            (void)impl_->child_index.erase(record.children[index].child);
            for (std::size_t rollback{}; rollback < inserted_children;
                 ++rollback) {
                (void)impl_->child_index.erase(record.children[rollback].child);
                (void)impl_->wire_identity_index.erase(
                    record.children[rollback].wire_identity_key);
            }
            result.status = CommitStatus::ReservationCapacityExceeded;
            return result;
        }
        ++inserted_children;
    }

    if (!impl_->finish_child_indexes(record)) {
        result.status = CommitStatus::ReservationCapacityExceeded;
        return result;
    }
    InstrumentSlot& instrument = impl_->instruments[*instrument_index];
    Quantity next_instrument = instrument.outstanding;
    for (std::size_t index = 0U; index < proposed.allocation_count; ++index) {
        next_instrument = *checked_add(
            next_instrument,
            proposed.allocations[index].quantity);
    }
    instrument.outstanding = next_instrument;
    ++instrument.open_parents;
    instrument.open_children += proposed.allocation_count;
    for (std::size_t index = 0U; index < proposed.allocation_count; ++index) {
        VenueSlot& venue = impl_->venues[record.children[index].venue_index];
        venue.outstanding = *checked_add(
            venue.outstanding,
            record.children[index].quantity);

        const BookSlotView* view = nullptr;
        for (std::size_t candidate_index = 0U;
             candidate_index < candidates->count;
             ++candidate_index) {
            if (candidates->candidates[candidate_index].venue ==
                record.children[index].venue) {
                view = fixed_views.by_candidate[candidate_index];
                break;
            }
        }
        if (venue.tx_credit_generation != view->tx_credit_generation) {
            venue.tx_credit_generation = view->tx_credit_generation;
            venue.reported_normal_tx_credits = view->normal_tx_credits;
            venue.reported_cancel_tx_credits =
                view->cancel_reserved_tx_credits;
            venue.reserved_normal_tx_credits = 0U;
            venue.reserved_cancel_tx_credits = 0U;
        }
        if (venue.throttle_generation != view->throttle_generation) {
            venue.throttle_generation = view->throttle_generation;
            venue.reported_throttle_credits = view->throttle_credits;
            venue.reserved_throttle_credits = 0U;
        }
        venue.reserved_normal_tx_credits +=
            proposed.planned_children[index].normal_tx_credit_delta;
        venue.reserved_cancel_tx_credits +=
            proposed.planned_children[index].cancel_tx_credit_delta;
        venue.reserved_throttle_credits +=
            proposed.planned_children[index].throttle_credit_delta;
    }
    impl_->touch_parent_slot(parent_slot);
    if (replacing) {
        const auto& old = impl_->parents[parent_slot];
        for (std::size_t i = 0; i < old.child_count; ++i)
            impl_->archived.push_back(old.children[i]);
    } else impl_->archive_for_reuse(impl_->parents[parent_slot]);
    impl_->sync_parent_slot_index_before_overwrite(parent_slot);
    impl_->parents[parent_slot] = record;
    impl_->sync_parent_slot_index_after_write(parent_slot);
    ++impl_->active_parents;
    impl_->reserved_execution_keys += *required_execution_keys;
    impl_->next_child_order_id += proposed.allocation_count;
    impl_->next_dispatch_attempt_id += proposed.allocation_count;
    ++impl_->state_generation;
    result.status = CommitStatus::Committed;
    result.kernel_state_generation = impl_->state_generation;
    return result;
}

ReleaseStatus RouteKernel::release_child(
    const ParentOrderId parent,
    const VenueId venue) noexcept {
    if (!impl_) {
        return ReleaseStatus::ParentNotFound;
    }
    if (impl_->recovery_only) {
        return ReleaseStatus::InvariantViolation;
    }
    const std::size_t slot = impl_->parent_slot(parent);
    if (slot == kInvalidIndex) {
        return ReleaseStatus::ParentNotFound;
    }
    Impl::ParentReservation& record = impl_->parents[slot];
    if (record.released_count == record.child_count) return ReleaseStatus::ParentNotFound;
    std::size_t child_index = kInvalidIndex;
    for (std::size_t index = 0U; index < record.child_count; ++index) {
        if (record.children[index].venue == venue &&
            !record.children[index].released) {
            child_index = index;
            break;
        }
    }
    if (child_index == kInvalidIndex) {
        return ReleaseStatus::VenueNotReserved;
    }
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return ReleaseStatus::GenerationExhausted;
    }
    InstrumentSlot& instrument =
        impl_->instruments[record.instrument_index];
    Impl::Reservation& reservation = record.children[child_index];
    const auto child_location = impl_->child_index.find(reservation.child);
    const auto wire_location =
        impl_->wire_identity_index.find(reservation.wire_identity_key);
    if (!child_location || !wire_location ||
        *child_location !=
            slot * kMaximumCandidatesPerInstrument + child_index ||
        *wire_location != *child_location) {
        return ReleaseStatus::InvariantViolation;
    }
    VenueSlot& venue_slot = impl_->venues[reservation.venue_index];
    if (instrument.outstanding < reservation.quantity ||
        venue_slot.outstanding < reservation.quantity ||
        instrument.open_children == 0U || impl_->active_parents == 0U ||
        record.released_count >= record.child_count ||
        (record.released_count + 1U == record.child_count &&
         instrument.open_parents == 0U)) {
        return ReleaseStatus::InvariantViolation;
    }
    impl_->touch_parent_slot(slot);
    LiveResult released;
    released.status = LiveStatus::Applied;
    impl_->terminal(record, reservation, ChildState::Canceled, released);
    if (released.status == LiveStatus::Rejected) return ReleaseStatus::InvariantViolation;
    ++impl_->state_generation;
    return ReleaseStatus::Released;
}

ActiveChildLookupResult RouteKernel::lookup_active_child(
    const ChildOrderId child) const noexcept {
    ActiveChildLookupResult result;
    if (!impl_) {
        result.status = ActiveChildLookupStatus::Unavailable;
        return result;
    }
    const auto location = impl_->child_index.find(child);
    if (!location) {
        return result;
    }
    const std::size_t parent_slot =
        *location / kMaximumCandidatesPerInstrument;
    const std::size_t child_slot =
        *location % kMaximumCandidatesPerInstrument;
    if (parent_slot >= impl_->parents.size()) {
        result.status = ActiveChildLookupStatus::Unavailable;
        return result;
    }
    const Impl::ParentReservation& parent = impl_->parents[parent_slot];
    if (parent.state != Impl::ParentSlotState::Occupied ||
        child_slot >= parent.child_count) {
        result.status = ActiveChildLookupStatus::Unavailable;
        return result;
    }
    const Impl::Reservation& reservation = parent.children[child_slot];
    if (reservation.child != child || reservation.released) {
        result.status = ActiveChildLookupStatus::Unavailable;
        return result;
    }
    result.snapshot.parent_order_id = parent.parent;
    result.snapshot.child_id = reservation.child;
    result.snapshot.venue_id = reservation.venue;
    result.snapshot.venue_session_id = reservation.venue_session_id;
    result.snapshot.venue_session_epoch = reservation.venue_session_epoch;
    result.snapshot.ownership_generation = reservation.ownership_generation;
    result.snapshot.last_dispatch_attempt_id =
        reservation.last_dispatch_attempt_id;
    result.snapshot.wire_identity = reservation.wire_identity;
    result.snapshot.state = reservation.cancel_pending
        ? ActiveChildOwnershipState::CancelPending
        : ActiveChildOwnershipState::Working;
    result.snapshot.pending_client_request_id =
        reservation.pending_client_request_id;
    result.snapshot.pending_client_sequence =
        reservation.pending_client_sequence;
    result.snapshot.pending_client_session_epoch =
        reservation.pending_client_session_epoch;
    result.snapshot.pending_cancel_attempt_id =
        reservation.pending_cancel_attempt_id;
    result.status = ActiveChildLookupStatus::Found;
    return result;
}

ActiveChildTransitionStatus RouteKernel::mark_cancel_pending(
    const ActiveChildCancelTransition& transition) noexcept {
    if (!impl_ || impl_->recovery_only || !transition.expected.child_id ||
        transition.client_request_id == 0U ||
        transition.client_sequence == 0U ||
        transition.client_session_epoch == 0U ||
        transition.dispatch_attempt_id == 0U) {
        return ActiveChildTransitionStatus::Rejected;
    }
    const ActiveChildLookupResult lookup =
        lookup_active_child(transition.expected.child_id);
    if (lookup.status != ActiveChildLookupStatus::Found) {
        return ActiveChildTransitionStatus::Terminal;
    }
    if (lookup.snapshot != transition.expected) {
        return ActiveChildTransitionStatus::StaleSnapshot;
    }
    if (lookup.snapshot.state == ActiveChildOwnershipState::CancelPending) {
        return lookup.snapshot.pending_client_request_id ==
                   transition.client_request_id &&
               lookup.snapshot.pending_client_sequence ==
                   transition.client_sequence &&
               lookup.snapshot.pending_client_session_epoch ==
                   transition.client_session_epoch
            ? ActiveChildTransitionStatus::AlreadyPendingSame
            : ActiveChildTransitionStatus::AlreadyPendingOther;
    }
    if (transition.dispatch_attempt_id <=
            lookup.snapshot.last_dispatch_attempt_id ||
        transition.dispatch_attempt_id < impl_->next_dispatch_attempt_id) {
        return ActiveChildTransitionStatus::Rejected;
    }
    if (transition.dispatch_attempt_id ==
            std::numeric_limits<std::uint64_t>::max() ||
        lookup.snapshot.ownership_generation ==
            std::numeric_limits<std::uint64_t>::max() ||
        impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return ActiveChildTransitionStatus::GenerationExhausted;
    }
    const auto location = impl_->child_index.find(transition.expected.child_id);
    if (!location) {
        return ActiveChildTransitionStatus::Rejected;
    }
    const std::size_t target_parent_slot =
        *location / kMaximumCandidatesPerInstrument;
    impl_->touch_parent_slot(target_parent_slot);
    Impl::ParentReservation& parent = impl_->parents[target_parent_slot];
    Impl::Reservation& reservation =
        parent.children[*location % kMaximumCandidatesPerInstrument];
    reservation.cancel_pending = true;
    reservation.pending_client_request_id = transition.client_request_id;
    reservation.pending_client_sequence = transition.client_sequence;
    reservation.pending_client_session_epoch =
        transition.client_session_epoch;
    reservation.pending_cancel_attempt_id = transition.dispatch_attempt_id;
    reservation.last_dispatch_attempt_id = transition.dispatch_attempt_id;
    ++reservation.ownership_generation;
    impl_->next_dispatch_attempt_id = transition.dispatch_attempt_id + 1U;
    ++impl_->state_generation;
    return ActiveChildTransitionStatus::Marked;
}

RequestStatus RouteKernel::request_status(const ParentOrder& order) const noexcept {
    const auto existing = parent(order.id);
    if (!existing) return RequestStatus::New;
    return existing->original == order ? RequestStatus::Replay : RequestStatus::Conflict;
}

std::optional<LiveParent> RouteKernel::parent(ParentOrderId id) const noexcept {
    const auto slot = impl_->parent_slot(id);
    if (slot != kInvalidIndex) return impl_->parents[slot].live;
    if (const auto i = impl_->completed_index.find(id)) return impl_->completed[*i];
    return {};
}

std::optional<LiveChild> RouteKernel::child(ChildOrderId id) const noexcept {
    if (const auto* active = impl_->active_child(id)) return *active;
    for (const auto& p : impl_->parents) {
        if (p.state != Impl::ParentSlotState::Occupied) continue;
        for (std::size_t i = 0; i < p.child_count; ++i)
            if (p.children[i].child == id) return p.children[i];
    }
    for (const auto& archived : impl_->archived)
        if (archived.child == id) return archived;
    return {};
}

std::size_t RouteKernel::pending_replacements(std::span<ParentOrder> output) const noexcept {
    std::size_t count = 0U;
    for (const auto& row : impl_->parents) {
        if (row.state != Impl::ParentSlotState::Occupied) continue;
        if (row.released_count == row.child_count &&
            row.live.state == ParentState::Routing &&
            row.live.pending_replace.has_value()) {
            if (count < output.size()) {
                output[count] = row.live.current;
            }
            ++count;
        }
    }
    const std::size_t written = std::min(count, output.size());
    std::sort(
        output.begin(),
        output.begin() + static_cast<std::ptrdiff_t>(written),
        [](const ParentOrder& left, const ParentOrder& right) {
            return left.id < right.id;
        });
    return count;
}

bool RouteKernel::bind_session(VenueId venue, std::uint64_t session_id, std::uint64_t epoch) noexcept {
    if (!venue || !session_id || !epoch) return false;
    for (std::size_t i = 0; i < impl_->wire_identity_planner_count; ++i) {
        auto& binding = impl_->wire_identity_planners[i];
        if (binding.venue != venue) continue;
        if (binding.venue_session_id == session_id && binding.venue_session_epoch == epoch) return true;
        binding.venue_session_id = session_id;
        binding.venue_session_epoch = epoch;
        ++impl_->state_generation;
        return true;
    }
    return false;
}

LiveResult RouteKernel::reject_parent(const ParentOrder& request, RemainderReason) noexcept {
    LiveResult r;
    r.parent = request.id;
    bool duplicate = false;
    const auto i = impl_->insertion_slot(request.id, duplicate);
    if (duplicate || impl_->completed_index.find(request.id)) {
        if (request_status(request) == RequestStatus::Replay) r.status = LiveStatus::Duplicate;
        else r.error = CommandError::ConflictingParentId;
        return r;
    }
    if (i == kInvalidIndex) { r.status = LiveStatus::CapacityExceeded; return r; }
    impl_->touch_parent_slot(i);
    auto& p = impl_->parents[i];
    impl_->archive_for_reuse(p);
    impl_->sync_parent_slot_index_before_overwrite(i);
    p = Impl::ParentReservation{};
    p.parent = request.id;
    p.state = Impl::ParentSlotState::Occupied;
    p.live.original = p.live.current = request;
    p.live.remainder = p.live.requested_total = request.quantity;
    p.live.state = ParentState::Rejected;
    impl_->sync_parent_slot_index_after_write(i);
    ++impl_->state_generation;
    r.status = LiveStatus::Applied;
    return r;
}

LiveResult RouteKernel::cancel(ParentOrderId id) noexcept {
    LiveResult result;
    result.parent = id;
    const auto i = impl_->parent_slot(id);
    if (i == kInvalidIndex) {
        result.error = impl_->completed_index.find(id) ? CommandError::ParentTerminal : CommandError::ParentNotFound;
        return result;
    }
    auto& p = impl_->parents[i];
    if (p.released_count == p.child_count) {
        if (p.live.state == ParentState::Routing && p.live.pending_replace) {
            impl_->touch_parent_slot(i);
            p.live.pending_replace.reset();
            p.live.remainder = Quantity{p.live.requested_total.units - p.live.filled.units};
            p.live.state = p.live.remainder ? ParentState::Canceled : ParentState::Filled;
            ++impl_->state_generation;
            result.status = LiveStatus::Applied;
            return result;
        }
        result.error = CommandError::ParentTerminal;
        return result;
    }
    const bool all_canceling = !p.live.pending_replace &&
        std::all_of(p.children.begin(), p.children.begin() + p.child_count,
                    [](const auto& c) { return c.released || c.cancel_pending; });
    if (p.live.state == ParentState::CancelPending || all_canceling) {
        result.status = LiveStatus::Duplicate;
        return result;
    }
    impl_->touch_parent_slot(i);
    p.live.pending_replace.reset();
    p.live.state = ParentState::CancelPending;
    return impl_->request_cancels(p);
}

LiveResult RouteKernel::replace(const ParentReplace& request) noexcept {
    LiveResult result;
    result.parent = request.id;
    const auto i = impl_->parent_slot(request.id);
    if (i == kInvalidIndex) {
        result.error = impl_->completed_index.find(request.id) ? CommandError::ParentTerminal : CommandError::ParentNotFound;
        return result;
    }
    auto& p = impl_->parents[i];
    if (p.live.pending_replace == request) { result.status = LiveStatus::Duplicate; return result; }
    if (p.released_count == p.child_count) { result.error = CommandError::ParentTerminal; return result; }
    const bool child_blocks_replace = std::any_of(
        p.children.begin(), p.children.begin() + p.child_count,
        [](const auto& c) {
            return !c.released &&
                   (c.cancel_pending || c.state == ChildState::Ambiguous ||
                    c.pending_reports != 0U || (c.recovered && !c.reconciled));
        });
    if (!request.new_total_quantity || request.new_limit_price.units <= 0 ||
        p.live.pending_replace || p.live.state != ParentState::Active || child_blocks_replace ||
        impl_->recovery_only || !impl_->routing_enabled || impl_->kill_switch) {
        result.error = impl_->kill_switch ? CommandError::KillSwitchActive : CommandError::InvalidCommand;
        return result;
    }
    if (request.new_total_quantity < p.live.filled) { result.error = CommandError::ReplacementBelowFilled; return result; }
    const auto& risk = impl_->instruments[p.instrument_index].limit;
    const auto notional = checked_notional(request.new_limit_price, request.new_total_quantity);
    if (request.new_total_quantity > risk.maximum_parent_quantity) result.error = CommandError::ParentQuantityLimit;
    else if (!notional || *notional > risk.maximum_parent_notional) result.error = CommandError::ParentNotionalLimit;
    else if (request.new_limit_price < risk.minimum_price || request.new_limit_price > risk.maximum_price)
        result.error = CommandError::PriceCollar;
    if (result.error != CommandError::None) return result;
    if (p.child_count > impl_->archived.capacity() - impl_->archived.size()) {
        result.status = LiveStatus::CapacityExceeded;
        return result;
    }
    impl_->touch_parent_slot(i);
    p.live.pending_replace = request;
    p.live.state = ParentState::ReplacePending;
    return impl_->request_cancels(p);
}

void RouteKernel::replacement_rejected(ParentOrderId id) noexcept {
    const auto i = impl_->parent_slot(id);
    if (i == kInvalidIndex) return;
    auto& p = impl_->parents[i].live;
    if (p.state != ParentState::Routing || !p.pending_replace) return;
    impl_->touch_parent_slot(i);
    p.pending_replace.reset();
    p.state = ParentState::Rejected;
    ++impl_->state_generation;
}

void RouteKernel::record_execution_capacity_refusal() noexcept {
    if (!impl_ || impl_->execution_capacity_refusals == std::numeric_limits<std::uint64_t>::max()) return;
    ++impl_->execution_capacity_refusals;
}

bool RouteKernel::set_cancel_wire(ChildOrderId id, InlineWireIdentity wire) noexcept {
    auto* r = impl_->active_child(id);
    if (!r || !r->cancel_pending || wire.size == 0 || wire.size > wire.bytes.size()) return false;
    if (r->cancel_wire.size != 0) return r->cancel_wire == wire;
    if (r->cancel_attempt_ordinal == std::numeric_limits<std::uint64_t>::max()) return false;
    const auto key = make_wire_identity_key(r->venue, r->venue_session_id, r->venue_session_epoch, wire);
    if (!impl_->identities.insert(key, 0)) return false;
    if (impl_->transition_active) {
        impl_->pending_identity_keys.push_back(key);
    }
    impl_->touch_parent_slot(impl_->parent_slot(r->parent));
    r->cancel_wire = wire;
    ++r->cancel_attempt_ordinal;
    ++impl_->state_generation;
    return true;
}

std::uint64_t RouteKernel::begin_dispatch(ChildOrderId id, adapters::DispatchAttemptKind kind,
                                          InlineWireIdentity cancel_wire, std::uint64_t expected_attempt) noexcept {
    auto* r = impl_->active_child(id);
    if (!r || (impl_->recovery_only && !(r->recovered && r->reconciled)) ||
        r->dispatch_pending || kind > adapters::DispatchAttemptKind::Cancel) return 0;
    if (impl_->last_started_attempt >= UINT64_MAX - 1U) return 0;
    // A prepared child may sit on another venue's queue while a proven-unsent
    // sibling retries. Number actual dispatch authorizations in commit order.
    const auto attempt = impl_->last_started_attempt + 1U;
    if (expected_attempt && expected_attempt != attempt) return 0;
    if (kind == adapters::DispatchAttemptKind::New) {
        if (r->state != ChildState::Prepared || r->venue_acknowledged || r->filled) return 0;
        impl_->touch_parent_slot(impl_->parent_slot(r->parent));
        if (!r->has_dispatched) r->dispatch_attempt_id = attempt;
        r->state = ChildState::DispatchStarted;
    } else {
        if (!r->cancel_pending || r->pending_cancel_attempt_id) return 0;
        if (cancel_wire.size && !set_cancel_wire(id, cancel_wire)) return 0;
        if (!r->cancel_wire.size) return 0;
        impl_->touch_parent_slot(impl_->parent_slot(r->parent));
        r->cancel_queued = false;
        r->pending_cancel_attempt_id = attempt;
    }
    r->dispatch_pending = true;
    r->has_dispatched = true;
    r->dispatch_kind = kind;
    r->last_dispatch_attempt_id = impl_->last_started_attempt = attempt;
    impl_->next_dispatch_attempt_id = std::max(impl_->next_dispatch_attempt_id, attempt + 1);
    ++impl_->state_generation;
    return r->last_dispatch_attempt_id;
}

LiveResult RouteKernel::dispatch_timeout(ChildOrderId id) noexcept {
    LiveResult out;
    auto* r = impl_->active_child(id);
    if (!r) { out.error = CommandError::InvalidCommand; return out; }
    const auto p_slot = impl_->parent_slot(r->parent);
    impl_->touch_parent_slot(p_slot);
    auto& p = impl_->parents[p_slot];
    r->dispatch_pending = false;
    r->state = ChildState::Ambiguous;
    p.live.state = ParentState::Suspended;
    out.parent = r->parent;
    out.status = LiveStatus::Applied;
    ++impl_->state_generation;
    return out;
}

LiveResult RouteKernel::dispatch_result(const adapters::LocalDispatchResult& event) noexcept {
    LiveResult out;
    auto* r = impl_->active_child(event.child);
    if (!r) { out.error = CommandError::InvalidCommand; return out; }
    out.parent = r->parent;
    if (event.attempt_id == 0U || event.venue != r->venue ||
        event.session_epoch != r->venue_session_epoch ||
        event.state > adapters::LocalDispatchState::Unknown) {
        out.error = CommandError::InvalidCommand;
        return out;
    }
    const auto p_slot = impl_->parent_slot(r->parent);
    if (event.kind == adapters::DispatchAttemptKind::New &&
        r->settled_new_attempt_id != 0U &&
        event.attempt_id == r->settled_new_attempt_id &&
        event.wire_order_id.size() == r->wire_identity.size &&
        std::memcmp(event.wire_order_id.data(), r->wire_identity.bytes.data(), r->wire_identity.size) == 0) {
        impl_->touch_parent_slot(p_slot);
        r->settled_new_attempt_id = 0U;
        out.status = LiveStatus::Ignored;
        ++impl_->state_generation;
        return out;
    }
    if (event.kind == adapters::DispatchAttemptKind::Cancel &&
        r->settled_cancel_attempt_id != 0U &&
        event.attempt_id == r->settled_cancel_attempt_id &&
        !event.wire_order_id.empty()) {
        impl_->touch_parent_slot(p_slot);
        r->settled_cancel_attempt_id = 0U;
        out.status = LiveStatus::Ignored;
        ++impl_->state_generation;
        return out;
    }
    const auto& wire = event.kind == adapters::DispatchAttemptKind::Cancel ? r->cancel_wire : r->wire_identity;
    if (r->last_dispatch_attempt_id != event.attempt_id || event.kind != r->dispatch_kind ||
        event.wire_order_id.size() != wire.size ||
        std::memcmp(event.wire_order_id.data(), wire.bytes.data(), wire.size) != 0 ||
        !r->dispatch_pending) {
        out.error = CommandError::InvalidCommand;
        return out;
    }
    impl_->touch_parent_slot(p_slot);
    r->dispatch_pending = false;
    auto& p = impl_->parents[p_slot];
    if (event.state == adapters::LocalDispatchState::Unknown) return dispatch_timeout(r->child);
    out.status = LiveStatus::Applied;
    if (event.state == adapters::LocalDispatchState::DefinitelyUnsent) {
        if (event.kind == adapters::DispatchAttemptKind::Cancel) {
            r->pending_cancel_attempt_id = 0;
            impl_->emit_cancel_if_ready(*r, out);
        } else if (r->venue_acknowledged || r->filled || r->state == ChildState::Working) {
            return dispatch_timeout(r->child);
        } else if (r->cancel_pending) {
            impl_->terminal(p, *r, ChildState::Canceled, out);
        } else {
            r->state = ChildState::Prepared;
            out.retry_new = r->child;
        }
    } else if (event.kind == adapters::DispatchAttemptKind::New) {
        if (r->cancel_pending) impl_->emit_cancel_if_ready(*r, out);
        else if (r->state == ChildState::DispatchStarted) r->state = ChildState::PendingAcknowledgement;
    }
    ++impl_->state_generation;
    return out;
}

LiveResult RouteKernel::execution(const adapters::NormalizedExecutionReport& report) noexcept {
    LiveResult out;
    if (!report.venue || !report.session_epoch || report.wire_order_id.empty() ||
        report.kind > adapters::ExecutionKind::CancelRejected || report.status > NormalizedOrderStatus::Rejected ||
        report.value_domain > adapters::ExecutionValueDomain::Venue ||
        (report.kind == adapters::ExecutionKind::CancelRejected &&
         (report.cancel_wire_order_id.empty() ||
          report.cancel_wire_order_id.size() > kInlineWireIdentityBytes))) {
        out.error = CommandError::InvalidCommand;
        return out;
    }
    auto* r = impl_->from_wire(report.venue, report.session_epoch, report.wire_order_id);
    if (!r) { out.status = LiveStatus::Ignored; return out; }
    out.parent = r->parent;
    const auto p_slot = impl_->parent_slot(r->parent);
    auto& p = impl_->parents[p_slot];
    const auto& id = report.execution_id.empty() ? report.durable_report_key : report.execution_id;
    if (id.empty() || id.size() > Impl::Execution{}.id.size()) return dispatch_timeout(r->child);
    const auto pos = impl_->execution_slot(report.venue, report.session_epoch, id);
    if (pos != kInvalidIndex && impl_->executions[pos].venue) {
        out.status = LiveStatus::Duplicate;
        return out;
    }
    if (report.kind == adapters::ExecutionKind::CancelRejected) {
        const bool matches_active_cancel =
            r->cancel_pending &&
            r->cancel_wire.size == report.cancel_wire_order_id.size() &&
            std::memcmp(
                r->cancel_wire.bytes.data(),
                report.cancel_wire_order_id.data(),
                r->cancel_wire.size) == 0;
        if (!matches_active_cancel) {
            out.status = LiveStatus::Ignored;
            return out;
        }
    }
    const auto qty = report.value_domain == adapters::ExecutionValueDomain::Venue
        ? *RationalConversion::create(r->quantity_conversion.denominator(), r->quantity_conversion.numerator())
        : RationalConversion{};
    const auto px = report.value_domain == adapters::ExecutionValueDomain::Venue
        ? *RationalConversion::create(r->price_conversion.denominator(), r->price_conversion.numerator())
        : RationalConversion{};
    const auto cumulative = qty.convert_exact(report.cumulative_quantity);
    const auto last = qty.convert_exact(report.last_quantity.value_or(Quantity{}));
    const auto price = px.convert_exact(report.last_price.value_or(Price{}));
    if (!cumulative || !last || !price || *cumulative > r->ordered ||
        (report.kind == adapters::ExecutionKind::Trade &&
         (!*last || *last > *cumulative || price->units <= 0 ||
          (p.live.current.side == Side::Buy ? *price > r->limit_price : *price < r->limit_price))))
        return dispatch_timeout(r->child);
    const auto leaves = report.leaves_quantity ? qty.convert_exact(*report.leaves_quantity) : std::optional<Quantity>{};
    if (report.leaves_quantity && (!leaves || leaves->units > r->ordered.units - cumulative->units))
        return dispatch_timeout(r->child);
    if (report.kind == adapters::ExecutionKind::Trade &&
        ((leaves && leaves->units != r->ordered.units - cumulative->units) ||
         (report.status != NormalizedOrderStatus::PartiallyFilled && report.status != NormalizedOrderStatus::Filled)))
        return dispatch_timeout(r->child);
    if (report.status == NormalizedOrderStatus::Filled && *cumulative != r->ordered)
        return dispatch_timeout(r->child);
    if (report.kind == adapters::ExecutionKind::Trade && *cumulative > r->filled) {
        const auto start = cumulative->units - last->units;
        if (start < r->filled.units) return dispatch_timeout(r->child);
        if (r->pending_reports) {
            bool handled_pending = false;
            bool pending_conflict = false;
            impl_->for_each_occupied_execution([&](std::size_t, const Impl::Execution& pending) {
                if (!pending.pending || pending.child != r->child ||
                    pending.kind != adapters::ExecutionKind::Trade) {
                    return true;
                }
                const auto pending_start = pending.cumulative.units - pending.last.units;
                if (start >= pending.cumulative.units || pending_start >= cumulative->units) {
                    return true;
                }
                if (pending_start == start && pending.cumulative == *cumulative &&
                    pending.status == report.status && pending.price == *price) {
                    if (impl_->unreserved_execution_slots() > 0U && pos != kInvalidIndex) {
                        impl_->touch_execution_inserted(pos);
                        auto& dup_slot = impl_->executions[pos];
                        dup_slot.venue = r->venue;
                        dup_slot.epoch = r->venue_session_epoch;
                        dup_slot.child = r->child;
                        std::memcpy(dup_slot.id.data(), id.data(), id.size());
                        dup_slot.id_size = static_cast<std::uint8_t>(id.size());
                        dup_slot.kind = report.kind;
                        dup_slot.status = report.status;
                        dup_slot.cumulative = *cumulative;
                        dup_slot.last = *last;
                        dup_slot.price = *price;
                        ++impl_->occupied_execution_keys;
                        impl_->mark_execution_occupied(pos);
                        out.canonicalized = true;
                    }
                    out.status = LiveStatus::Applied;
                    handled_pending = true;
                    return false;
                }
                pending_conflict = true;
                return false;
            });
            if (pending_conflict) return dispatch_timeout(r->child);
            if (handled_pending) return out;
        }
    }

    const std::size_t unreserved_free = impl_->unreserved_execution_slots();
    const bool is_terminal_status =
        report.status == NormalizedOrderStatus::Canceled ||
        report.status == NormalizedOrderStatus::Rejected ||
        (report.status == NormalizedOrderStatus::Filled && report.kind != adapters::ExecutionKind::Trade);

    bool store_in_executions = true;
    if (report.kind == adapters::ExecutionKind::Trade) {
        if (*cumulative <= r->filled) {
            if (unreserved_free == 0U || pos == kInvalidIndex) {
                out.status = LiveStatus::Applied;
                return out;
            }
        } else if (r->reserved_fill_credits > 0U) {
            if (pos == kInvalidIndex) {
                (void)dispatch_timeout(r->child);
                out.status = LiveStatus::CapacityExceeded;
                return out;
            }
            impl_->touch_parent_slot(p_slot);
            const auto venue_last = r->quantity_conversion.convert_exact(*last);
            const std::uint64_t raw_delta =
                venue_last && venue_last->units != 0U ? venue_last->units : 1U;
            const std::uint64_t consumed = std::min(r->reserved_fill_credits, raw_delta);
            r->reserved_fill_credits -= consumed;
            impl_->reserved_execution_keys -=
                std::min(impl_->reserved_execution_keys, static_cast<std::size_t>(consumed));
        } else if (unreserved_free == 0U || pos == kInvalidIndex) {
            (void)dispatch_timeout(r->child);
            out.status = LiveStatus::CapacityExceeded;
            return out;
        }
    } else if (is_terminal_status) {
        if (r->reserved_terminal_credits > 0U) {
            if (pos == kInvalidIndex) {
                (void)dispatch_timeout(r->child);
                out.status = LiveStatus::CapacityExceeded;
                return out;
            }
            impl_->touch_parent_slot(p_slot);
            --r->reserved_terminal_credits;
            impl_->reserved_execution_keys -=
                std::min<std::size_t>(impl_->reserved_execution_keys, 1U);
        } else if (unreserved_free == 0U || pos == kInvalidIndex) {
            (void)dispatch_timeout(r->child);
            out.status = LiveStatus::CapacityExceeded;
            return out;
        }
    } else {
        if (report.kind != adapters::ExecutionKind::CancelRejected &&
            r->reserved_ack_credits > 0U) {
            if (pos == kInvalidIndex) {
                (void)dispatch_timeout(r->child);
                out.status = LiveStatus::CapacityExceeded;
                return out;
            }
            impl_->touch_parent_slot(p_slot);
            --r->reserved_ack_credits;
            impl_->reserved_execution_keys -=
                std::min<std::size_t>(impl_->reserved_execution_keys, 1U);
        } else if (unreserved_free > 0U && pos != kInvalidIndex) {
            // Unreserved slack slot available; record non-terminal status/reject normally.
        } else {
            // Zero unreserved slack: protect open children's reserved fill & terminal credits!
            if (*cumulative > r->filled) {
                (void)dispatch_timeout(r->child);
                out.status = LiveStatus::CapacityExceeded;
                return out;
            }
            store_in_executions = false;
        }
    }

    impl_->touch_parent_slot(p_slot);
    if (store_in_executions) {
        impl_->touch_execution_inserted(pos);
    }
    Impl::Execution transient_event{};
    Impl::Execution& e = store_in_executions ? impl_->executions[pos] : transient_event;
    e.venue = r->venue;
    e.epoch = r->venue_session_epoch;
    e.child = r->child;
    std::memcpy(e.id.data(), id.data(), id.size());
    e.id_size = static_cast<std::uint8_t>(id.size());
    e.kind = report.kind;
    e.status = report.status;
    e.cumulative = *cumulative;
    e.last = *last;
    e.price = *price;
    if (store_in_executions) {
        ++impl_->occupied_execution_keys;
        impl_->mark_execution_occupied(pos);
    }
    out.status = LiveStatus::Applied;
    out.canonicalized = true;

    auto apply = [&](Impl::Execution& event) {
        if (event.kind == adapters::ExecutionKind::Trade) {
            if (event.cumulative.units - event.last.units != r->filled.units) return false;
            impl_->book_fill(p, *r, event.last, out);
            if (out.status == LiveStatus::Rejected) return false;
        } else if (event.cumulative > r->filled) return false;
        else if (event.status == NormalizedOrderStatus::Canceled || event.status == NormalizedOrderStatus::Rejected) {
            bool has_pending_trade = false;
            if (r->pending_reports) {
                impl_->for_each_occupied_execution([&](std::size_t, const Impl::Execution& pending) {
                    if (pending.child == r->child && pending.pending &&
                        pending.kind == adapters::ExecutionKind::Trade) {
                        has_pending_trade = true;
                        return false;
                    }
                    return true;
                });
            }
            if (has_pending_trade) return false;
        }
        if (r->dispatch_pending && r->dispatch_kind == adapters::DispatchAttemptKind::New) {
            r->settled_new_attempt_id = r->last_dispatch_attempt_id;
            r->dispatch_pending = false;
        }
        if (event.kind == adapters::ExecutionKind::Acknowledged ||
            event.kind == adapters::ExecutionKind::Trade ||
            event.status == NormalizedOrderStatus::Working ||
            event.status == NormalizedOrderStatus::PartiallyFilled ||
            event.status == NormalizedOrderStatus::Filled) {
            r->venue_acknowledged = true;
        }
        if (event.status == NormalizedOrderStatus::Filled)
            impl_->terminal(p, *r, ChildState::Filled, out);
        else if (event.status == NormalizedOrderStatus::Canceled || event.status == NormalizedOrderStatus::Rejected)
            impl_->terminal(p, *r, event.status == NormalizedOrderStatus::Canceled ?
                            ChildState::Canceled : ChildState::Rejected, out);
        else {
            if (event.kind == adapters::ExecutionKind::CancelRejected) {
                if (r->dispatch_pending && r->dispatch_kind == adapters::DispatchAttemptKind::Cancel) {
                    r->settled_cancel_attempt_id = r->last_dispatch_attempt_id;
                    r->dispatch_pending = false;
                }
                r->cancel_pending = false;
                r->cancel_queued = false;
                r->pending_cancel_attempt_id = 0;
                r->cancel_wire = {};
                r->venue_acknowledged = true;
                p.live.pending_replace.reset();
                impl_->refresh_active_parent_state(p);
            }
            r->state = r->cancel_pending ? ChildState::CancelPending : ChildState::Working;
        }
        return out.status != LiveStatus::Rejected;
    };
    if (!apply(e)) {
        if (out.status == LiveStatus::Rejected) return out;
        e.pending = true;
        ++r->pending_reports;
        (void)dispatch_timeout(r->child);
        return out;
    }
    while (r->pending_reports && !r->released) {
        const auto count = r->pending_reports;
        bool aborted = false;
        impl_->for_each_occupied_execution([&](const std::size_t pending_pos, Impl::Execution& pending) {
            if (!pending.pending || pending.child != r->child) return true;
            if (!apply(pending)) {
                if (out.status == LiveStatus::Rejected) {
                    aborted = true;
                    return false;
                }
                return true;
            }
            impl_->touch_execution_pending_cleared(pending_pos);
            pending.pending = false;
            --r->pending_reports;
            return !r->released;
        });
        if (aborted) return out;
        if (count == r->pending_reports) {
            (void)dispatch_timeout(r->child);
            return out;
        }
    }
    if (!r->released) {
        if (r->cancel_pending) impl_->emit_cancel_if_ready(*r, out);
        impl_->refresh_active_parent_state(p);
    }
    ++impl_->state_generation;
    return out;
}

LiveResult RouteKernel::reconcile(const ReconciliationEvent& event) noexcept {
    LiveResult out;
    auto* r = impl_->active_child(event.child);
    if (!r) { out.error = CommandError::InvalidCommand; return out; }
    const auto p_slot = impl_->parent_slot(r->parent);
    auto& p = impl_->parents[p_slot];
    out.parent = r->parent;
    if (r->state == ChildState::Prepared && event.disposition != ReconciliationDisposition::DefinitelyUnsent) {
        out.error = CommandError::InvalidCommand;
        return out;
    }
    if (event.disposition == ReconciliationDisposition::Unresolved) return dispatch_timeout(r->child);
    if (event.disposition > ReconciliationDisposition::Unresolved) {
        out.error = CommandError::InvalidCommand;
        return out;
    }
    if (event.disposition == ReconciliationDisposition::DefinitelyUnsent) {
        if (r->state != ChildState::Prepared &&
            (!(r->state == ChildState::DispatchStarted || r->state == ChildState::Ambiguous) || !r->has_dispatched)) {
            out.error = CommandError::InvalidCommand;
            return out;
        }
        if (event.cumulative_quantity != r->filled || (r->filled && r->dispatch_kind == adapters::DispatchAttemptKind::New))
            return out;
        if (r->dispatch_kind != adapters::DispatchAttemptKind::Cancel &&
            (r->venue_acknowledged || r->filled)) {
            return dispatch_timeout(r->child);
        }
        impl_->touch_parent_slot(p_slot);
        r->dispatch_pending = false;
        if (r->recovered && !r->reconciled) { --impl_->unreconciled_children; r->reconciled = true; }
        if (r->dispatch_kind == adapters::DispatchAttemptKind::Cancel) {
            r->cancel_pending = true;
            r->state = ChildState::CancelPending;
            r->pending_cancel_attempt_id = 0;
            r->cancel_queued = false;
            impl_->emit_cancel_if_ready(*r, out);
        } else if (r->cancel_pending) impl_->terminal(p, *r, ChildState::Canceled, out);
        else {
            r->state = ChildState::Prepared;
            impl_->refresh_active_parent_state(p);
            out.retry_new = r->child;
        }
        if (out.error != CommandError::None) return out;
        ++impl_->state_generation;
        out.status = LiveStatus::Applied;
        return out;
    }
    // A status observation cannot supply the missing execution price or prove
    // the individual missing fills. Keep that quantity reserved for execution replay.
    if (r->pending_reports || event.cumulative_quantity != r->filled ||
        (event.disposition == ReconciliationDisposition::TerminalFilled && event.cumulative_quantity != r->ordered))
        return dispatch_timeout(r->child);
    impl_->touch_parent_slot(p_slot);
    if (event.disposition == ReconciliationDisposition::Working) {
        r->venue_acknowledged = true;
        r->state = r->cancel_pending ? ChildState::CancelPending : ChildState::Working;
        if (r->recovered && !r->reconciled) { --impl_->unreconciled_children; r->reconciled = true; }
        r->dispatch_pending = false;
        if (r->cancel_pending) {
            r->pending_cancel_attempt_id = 0;
            r->cancel_queued = false;
            impl_->emit_cancel_if_ready(*r, out);
        }
        impl_->refresh_active_parent_state(p);
    } else {
        const auto state = event.disposition == ReconciliationDisposition::TerminalFilled ? ChildState::Filled :
            (event.disposition == ReconciliationDisposition::TerminalCanceled ? ChildState::Canceled : ChildState::Rejected);
        impl_->terminal(p, *r, state, out);
    }
    if (out.error != CommandError::None) return out;
    out.status = LiveStatus::Applied;
    ++impl_->state_generation;
    return out;
}

SorSnapshot RouteKernel::inspect() const {
    SorSnapshot result;
    result.candidate_table_generation = impl_->candidate_generation;
    result.risk_generation = impl_->configured_risk_generation;
    result.routing_enabled = impl_->routing_enabled && !impl_->recovery_only;
    result.kill_switch = impl_->kill_switch;
    result.last_dispatch_attempt_id = impl_->last_started_attempt;
    result.execution_dedup_capacity = impl_->execution_key_capacity;
    result.execution_dedup_occupied = impl_->occupied_execution_keys;
    result.execution_dedup_reserved = impl_->reserved_execution_keys;
    result.execution_capacity_refusals = impl_->execution_capacity_refusals;
    auto emit = [&](const LiveChild& c, ParentSnapshot& parent_snapshot) {
        ChildSnapshot child_snapshot;
        child_snapshot.id = c.child;
        child_snapshot.parent = c.parent;
        child_snapshot.parent_revision = c.parent_revision;
        child_snapshot.venue = c.venue;
        child_snapshot.session_epoch = c.venue_session_epoch;
        child_snapshot.wire_order_id.assign(reinterpret_cast<const char*>(c.wire_identity.bytes.data()), c.wire_identity.size);
        child_snapshot.cancel_wire_order_id.assign(reinterpret_cast<const char*>(c.cancel_wire.bytes.data()), c.cancel_wire.size);
        child_snapshot.ordered = c.ordered;
        child_snapshot.venue_ordered = c.venue_ordered;
        child_snapshot.filled = c.filled;
        child_snapshot.limit_price = c.limit_price;
        child_snapshot.venue_limit_price = c.venue_limit_price;
        child_snapshot.state = c.state;
        child_snapshot.risk_reservation = c.quantity;
        child_snapshot.quantity_conversion = c.quantity_conversion;
        child_snapshot.price_conversion = c.price_conversion;
        if (c.dispatch_pending) {
            child_snapshot.active_dispatch_attempt = DispatchAttemptSnapshot{
                c.dispatch_kind, c.last_dispatch_attempt_id, c.venue, c.venue_session_epoch,
                c.dispatch_kind == adapters::DispatchAttemptKind::New ? child_snapshot.wire_order_id : child_snapshot.cancel_wire_order_id};
        }
        parent_snapshot.children.push_back(c.child);
        result.children.push_back(std::move(child_snapshot));
    };
    auto emit_parent = [&](const LiveParent& p, std::span<const Impl::Reservation> children) {
        ParentSnapshot snapshot;
        snapshot.order = p.current;
        snapshot.revision = p.revision;
        snapshot.requested_total = p.requested_total;
        snapshot.cumulative_filled = p.filled;
        snapshot.explicit_remainder = p.remainder;
        snapshot.state = p.state;
        snapshot.pending_replace = p.pending_replace;
        for (const auto& c : children) emit(c, snapshot);
        result.parents.push_back(std::move(snapshot));
    };
    for (const auto& row : impl_->parents) {
        if (row.state == Impl::ParentSlotState::Occupied)
            emit_parent(row.live, std::span{row.children}.first(row.child_count));
    }
    for (const auto& p : impl_->completed) emit_parent(p, {});
    std::sort(result.parents.begin(), result.parents.end(), [](const auto& a, const auto& b) { return a.order.id < b.order.id; });
    for (const auto& c : impl_->archived) {
        const auto position = std::lower_bound(result.parents.begin(), result.parents.end(), c.parent,
            [](const auto& p, ParentOrderId id) { return p.order.id < id; });
        if (position == result.parents.end() || position->order.id != c.parent)
            throw std::logic_error("archived child has no retained parent");
        emit(c, *position);
    }
    for (auto& p : result.parents) std::sort(p.children.begin(), p.children.end());
    std::sort(result.children.begin(), result.children.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    return result;
}

bool RouteKernel::begin_recovery() noexcept {
    if (!impl_ || impl_->recovery_only || impl_->active_parents != 0U) {
        return false;
    }
    impl_->kill_switch = true;
    impl_->routing_enabled = false;
    impl_->recovery_only = true;
    impl_->unreconciled_children = 0U;
    return true;
}

RecoveryImportStatus RouteKernel::restore_recovered_parent(
    const RecoveredParentReservation& source) noexcept {
    if (!impl_ || !impl_->recovery_only) {
        return RecoveryImportStatus::NotRecoveryOnly;
    }
    if (!source.parent.id || !source.parent.instrument ||
        !source.parent.quantity || source.parent.limit_price.units <= 0 ||
        !valid_side(source.parent.side) || !valid_intent(source.parent.intent) ||
        source.filled > source.parent.quantity ||
        source.remainder.units > source.parent.quantity.units - source.filled.units ||
        source.child_count == 0U ||
        source.child_count > source.children.size()) {
        return RecoveryImportStatus::InvalidReservation;
    }
    if (impl_->completed_index.find(source.parent.id)) return RecoveryImportStatus::DuplicateParent;
    if (source.candidate_table_generation != impl_->candidate_generation ||
        source.risk_generation != impl_->configured_risk_generation) {
        return RecoveryImportStatus::ConfigurationMismatch;
    }
    if (source.kernel_state_generation != 0U &&
        source.kernel_state_generation != impl_->state_generation) {
        return RecoveryImportStatus::StateGenerationMismatch;
    }

    const std::size_t existing_slot = impl_->parent_slot(source.parent.id);
    if (existing_slot != kInvalidIndex) {
        const Impl::ParentReservation& existing =
            impl_->parents[existing_slot];
        if (existing.child_count != source.child_count) {
            return RecoveryImportStatus::DuplicateParent;
        }
        for (std::size_t index{}; index < source.child_count; ++index) {
            const Impl::Reservation& left = existing.children[index];
            const RecoveredChildReservation& right = source.children[index];
            if (left.child != right.child_order_id ||
                left.dispatch_attempt_id != right.dispatch_attempt_id ||
                left.last_dispatch_attempt_id !=
                    right.last_dispatch_attempt_id ||
                left.venue != right.venue ||
                left.venue_session_id != right.venue_session_id ||
                left.venue_session_epoch != right.venue_session_epoch ||
                left.ownership_generation != right.ownership_generation ||
                left.wire_identity != right.wire_identity || left.cancel_wire != right.cancel_wire ||
                left.quantity != right.remaining_quantity ||
                left.cancel_pending != right.cancel_pending ||
                left.pending_client_request_id !=
                    right.pending_client_request_id ||
                left.pending_client_sequence !=
                    right.pending_client_sequence ||
                left.pending_client_session_epoch !=
                    right.pending_client_session_epoch ||
                left.pending_cancel_attempt_id !=
                    right.pending_cancel_attempt_id) {
                return RecoveryImportStatus::DuplicateParent;
            }
        }
        return RecoveryImportStatus::AlreadyImported;
    }
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return RecoveryImportStatus::GenerationExhausted;
    }
    bool duplicate{};
    const std::size_t parent_slot =
        impl_->insertion_slot(source.parent.id, duplicate);
    if (duplicate) {
        return RecoveryImportStatus::DuplicateParent;
    }
    if (parent_slot == kInvalidIndex ||
        impl_->active_parents >= impl_->parents.size()) {
        return RecoveryImportStatus::CapacityExceeded;
    }
    const auto instrument_index =
        impl_->instrument_index.find(source.parent.instrument);
    if (!instrument_index ||
        *instrument_index > std::numeric_limits<std::uint16_t>::max()) {
        return RecoveryImportStatus::RiskViolation;
    }
    InstrumentSlot& instrument = impl_->instruments[*instrument_index];
    const auto parent_notional = checked_notional(
        source.parent.limit_price, source.parent.quantity);
    if (!instrument.limit.allowed ||
        source.parent.quantity > instrument.limit.maximum_parent_quantity ||
        !parent_notional ||
        *parent_notional > instrument.limit.maximum_parent_notional ||
        source.parent.limit_price < instrument.limit.minimum_price ||
        source.parent.limit_price > instrument.limit.maximum_price ||
        instrument.outstanding != source.instrument_outstanding_before ||
        instrument.open_parents != source.instrument_open_parents_before ||
        instrument.open_children != source.instrument_open_children_before) {
        return RecoveryImportStatus::CounterMismatch;
    }

    Quantity added{};
    std::uint64_t maximum_child{};
    std::uint64_t maximum_attempt{};
    for (std::size_t index{}; index < source.child_count; ++index) {
        const RecoveredChildReservation& child = source.children[index];
        const bool pending_shape = child.cancel_pending
            ? child.pending_client_request_id != 0U &&
                  child.pending_client_sequence != 0U &&
                  child.pending_client_session_epoch != 0U &&
                  child.pending_cancel_attempt_id != 0U &&
                  child.last_dispatch_attempt_id ==
                      child.pending_cancel_attempt_id &&
                  child.pending_cancel_attempt_id > child.dispatch_attempt_id
            : child.pending_client_request_id == 0U &&
                  child.pending_client_sequence == 0U &&
                  child.pending_client_session_epoch == 0U &&
                  child.pending_cancel_attempt_id == 0U &&
                  child.last_dispatch_attempt_id == child.dispatch_attempt_id;
        if (!child.child_order_id || child.dispatch_attempt_id == 0U ||
            child.last_dispatch_attempt_id == 0U || !child.venue ||
            child.venue_session_id == 0U || child.venue_session_epoch == 0U ||
            child.ownership_generation == 0U ||
            child.wire_identity.size == 0U ||
            child.wire_identity.size > child.wire_identity.bytes.size() ||
            child.cancel_wire.size > child.cancel_wire.bytes.size() ||
            !pending_shape || !child.remaining_quantity || child.remaining_quantity > child.ordered ||
            !child.venue_ordered || child.limit_price.units <= 0 || child.venue_limit_price.units <= 0 ||
            child.tx_credit_generation == 0U ||
            child.throttle_generation == 0U ||
            child.normal_tx_credit_delta == 0U ||
            child.throttle_credit_delta == 0U ||
            child.normal_tx_credit_delta > child.reported_normal_tx_credits ||
            child.cancel_tx_credit_delta > child.reported_cancel_tx_credits ||
            child.throttle_credit_delta > child.reported_throttle_credits) {
            return RecoveryImportStatus::InvalidReservation;
        }
        for (std::size_t prior{}; prior < index; ++prior) {
            if (source.children[prior].child_order_id == child.child_order_id ||
                source.children[prior].dispatch_attempt_id ==
                    child.dispatch_attempt_id ||
                source.children[prior].venue == child.venue) {
                return RecoveryImportStatus::InvalidReservation;
            }
        }
        if (impl_->child_index.find(child.child_order_id)) {
            return RecoveryImportStatus::DuplicateParent;
        }
        const WireIdentityKey identity_key = make_wire_identity_key(
            child.venue,
            child.venue_session_id,
            child.venue_session_epoch,
            child.wire_identity);
        if (impl_->identities.find(identity_key)) {
            return RecoveryImportStatus::InvalidReservation;
        }
        for (std::size_t prior{}; prior < index; ++prior) {
            const RecoveredChildReservation& previous = source.children[prior];
            if (make_wire_identity_key(
                    previous.venue,
                    previous.venue_session_id,
                    previous.venue_session_epoch,
                    previous.wire_identity) == identity_key) {
                return RecoveryImportStatus::InvalidReservation;
            }
        }
        if (impl_->wire_identity_mode == WireIdentityMode::RequireRegistered) {
            const WireIdentityPlannerBinding* const binding =
                impl_->find_wire_identity_planner(child.venue);
            InlineWireIdentity expected_identity;
            if (binding == nullptr ||
                binding->venue_session_id != child.venue_session_id ||
                binding->venue_session_epoch != child.venue_session_epoch) {
                return RecoveryImportStatus::ConfigurationMismatch;
            }
            const WireIdentityPlanRequest request{
                child.venue,
                child.child_order_id,
                child.dispatch_attempt_id,
                child.venue_session_id,
                child.venue_session_epoch,
                source.parent.id,
                1,
                binding->context,
                1U,
            };
            if (binding->planner(request, expected_identity) !=
                    WireIdentityPlanStatus::Planned ||
                expected_identity != child.wire_identity) {
                return RecoveryImportStatus::InvalidReservation;
            }
            if (binding->cancel_planner) {
                InlineWireIdentity expected_cancel;
                if (binding->cancel_planner(request, expected_cancel) != WireIdentityPlanStatus::Planned ||
                    expected_cancel != child.cancel_wire)
                    return RecoveryImportStatus::InvalidReservation;
            }
        }
        const auto venue_index = impl_->venue_index.find(child.venue);
        if (!venue_index ||
            *venue_index > std::numeric_limits<std::uint16_t>::max()) {
            return RecoveryImportStatus::RiskViolation;
        }
        const VenueSlot& venue = impl_->venues[*venue_index];
        if (!venue.limit.allowed ||
            venue.outstanding != source.venue_outstanding_before[index] ||
            source.venue_outstanding_after[index] !=
                checked_add(
                    source.venue_outstanding_before[index],
                    child.remaining_quantity).value_or(Quantity{}) ||
            source.venue_outstanding_after[index] >
                venue.limit.maximum_outstanding) {
            return RecoveryImportStatus::CounterMismatch;
        }
        const bool same_tx_generation =
            venue.tx_credit_generation == child.tx_credit_generation;
        const bool same_throttle_generation =
            venue.throttle_generation == child.throttle_generation;
        const std::uint32_t reserved_normal = same_tx_generation ?
            venue.reserved_normal_tx_credits : 0U;
        const std::uint32_t reserved_cancel = same_tx_generation ?
            venue.reserved_cancel_tx_credits : 0U;
        const std::uint32_t reserved_throttle = same_throttle_generation ?
            venue.reserved_throttle_credits : 0U;
        if ((same_tx_generation &&
             (venue.reported_normal_tx_credits !=
                  child.reported_normal_tx_credits ||
              venue.reported_cancel_tx_credits !=
                  child.reported_cancel_tx_credits)) ||
            (same_throttle_generation &&
             venue.reported_throttle_credits !=
                 child.reported_throttle_credits) ||
            child.normal_tx_credit_delta >
                child.reported_normal_tx_credits -
                    std::min(
                        child.reported_normal_tx_credits,
                        reserved_normal) ||
            child.cancel_tx_credit_delta >
                child.reported_cancel_tx_credits -
                    std::min(
                        child.reported_cancel_tx_credits,
                        reserved_cancel) ||
            child.throttle_credit_delta >
                child.reported_throttle_credits -
                    std::min(
                        child.reported_throttle_credits,
                        reserved_throttle)) {
            return RecoveryImportStatus::CreditGenerationMismatch;
        }
        const auto next_added = checked_add(added, child.remaining_quantity);
        if (!next_added ||
            child.remaining_quantity > instrument.limit.maximum_child_quantity) {
            return RecoveryImportStatus::RiskViolation;
        }
        added = *next_added;
        maximum_child = std::max(
            maximum_child, child.child_order_id.value());
        maximum_attempt = std::max(
            maximum_attempt, child.last_dispatch_attempt_id);
    }
    const auto expected_instrument_after = checked_add(
        source.instrument_outstanding_before, added);
    if (added.units > source.parent.quantity.units - source.filled.units - source.remainder.units ||
        !expected_instrument_after ||
        *expected_instrument_after != source.instrument_outstanding_after ||
        source.instrument_outstanding_after >
            instrument.limit.maximum_gross_outstanding ||
        source.instrument_open_parents_before ==
            std::numeric_limits<std::uint64_t>::max() ||
        source.instrument_open_parents_after !=
            source.instrument_open_parents_before + 1U ||
        source.child_count >
            std::numeric_limits<std::uint64_t>::max() -
                source.instrument_open_children_before ||
        source.instrument_open_children_after !=
            source.instrument_open_children_before + source.child_count ||
        source.instrument_open_parents_after >
            instrument.limit.maximum_open_parents ||
        source.instrument_open_children_after >
            instrument.limit.maximum_open_children ||
        maximum_child == std::numeric_limits<std::uint64_t>::max() ||
        maximum_attempt == std::numeric_limits<std::uint64_t>::max()) {
        return RecoveryImportStatus::RiskViolation;
    }

    Impl::ParentReservation target;
    target.state = Impl::ParentSlotState::Occupied;
    target.parent = source.parent.id;
    target.live.original = target.live.current = source.parent;
    target.live.requested_total = source.parent.quantity;
    target.live.filled = source.filled;
    target.live.remainder = source.remainder;
    target.instrument_index = static_cast<std::uint16_t>(*instrument_index);
    target.child_count = source.child_count;
    for (std::size_t index{}; index < source.child_count; ++index) {
        const RecoveredChildReservation& source_child = source.children[index];
        const auto venue_index = impl_->venue_index.find(source_child.venue);
        Impl::Reservation& child = target.children[index];
        child.child = source_child.child_order_id;
        child.parent = target.parent;
        child.ordered = source_child.ordered;
        child.venue_ordered = source_child.venue_ordered;
        child.filled = Quantity{child.ordered.units - source_child.remaining_quantity.units};
        child.limit_price = source_child.limit_price;
        child.venue_limit_price = source_child.venue_limit_price;
        const auto set_index = impl_->candidate_set_index.find(source.parent.instrument);
        if (!set_index) return RecoveryImportStatus::ConfigurationMismatch;
        const auto& set = impl_->candidate_sets[*set_index];
        const auto candidate = std::find_if(set.candidates.begin(), set.candidates.begin() + set.count,
            [&](const auto& entry) { return entry.venue == source_child.venue; });
        if (candidate == set.candidates.begin() + set.count ||
            candidate->price_conversion.convert_exact(child.limit_price) != child.venue_limit_price ||
            candidate->quantity_conversion.convert_exact(child.ordered) != child.venue_ordered)
            return RecoveryImportStatus::ConfigurationMismatch;
        child.price_conversion = candidate->price_conversion;
        child.quantity_conversion = candidate->quantity_conversion;
        child.has_dispatched = true;
        child.dispatch_kind = source_child.cancel_pending ? adapters::DispatchAttemptKind::Cancel
                                                         : adapters::DispatchAttemptKind::New;
        child.state = !source_child.reconciled ? ChildState::Ambiguous :
            (source_child.cancel_pending ? ChildState::CancelPending : ChildState::Working);
        child.dispatch_attempt_id = source_child.dispatch_attempt_id;
        child.last_dispatch_attempt_id =
            source_child.last_dispatch_attempt_id;
        child.venue = source_child.venue;
        child.venue_session_id = source_child.venue_session_id;
        child.venue_session_epoch = source_child.venue_session_epoch;
        child.ownership_generation = source_child.ownership_generation;
        child.wire_identity = source_child.wire_identity;
        child.cancel_wire = source_child.cancel_wire;
        child.cancel_attempt_ordinal = child.cancel_wire.size != 0U ? 1U : 0U;
        child.wire_identity_key = make_wire_identity_key(
            source_child.venue,
            source_child.venue_session_id,
            source_child.venue_session_epoch,
            source_child.wire_identity);
        child.quantity = source_child.remaining_quantity;
        child.venue_index = static_cast<std::uint16_t>(*venue_index);
        child.tx_credit_generation = source_child.tx_credit_generation;
        child.throttle_generation = source_child.throttle_generation;
        child.normal_tx_credit_delta = source_child.normal_tx_credit_delta;
        child.cancel_tx_credit_delta = source_child.cancel_tx_credit_delta;
        child.throttle_credit_delta = source_child.throttle_credit_delta;
        child.recovered = true;
        child.reconciled = source_child.reconciled;
        child.cancel_pending = source_child.cancel_pending;
        child.pending_client_request_id =
            source_child.pending_client_request_id;
        child.pending_client_sequence = source_child.pending_client_sequence;
        child.pending_client_session_epoch =
            source_child.pending_client_session_epoch;
        child.pending_cancel_attempt_id =
            source_child.pending_cancel_attempt_id;
    }

    for (std::size_t index{}; index < source.child_count; ++index) {
        if (impl_->child_index.find(target.children[index].child) ||
            impl_->wire_identity_index.find(
                target.children[index].wire_identity_key)) {
            return RecoveryImportStatus::CapacityExceeded;
        }
    }
    std::size_t inserted_children{};
    for (std::size_t index{}; index < source.child_count; ++index) {
        const std::size_t location =
            parent_slot * kMaximumCandidatesPerInstrument + index;
        if (!impl_->child_index.insert(target.children[index].child, location) ||
            !impl_->wire_identity_index.insert(
                target.children[index].wire_identity_key, location)) {
            (void)impl_->child_index.erase(target.children[index].child);
            for (std::size_t rollback{}; rollback < inserted_children;
                 ++rollback) {
                (void)impl_->child_index.erase(target.children[rollback].child);
                (void)impl_->wire_identity_index.erase(
                    target.children[rollback].wire_identity_key);
            }
            return RecoveryImportStatus::CapacityExceeded;
        }
        ++inserted_children;
    }

    if (!impl_->finish_child_indexes(target)) return RecoveryImportStatus::DuplicateParent;
    instrument.outstanding = source.instrument_outstanding_after;
    instrument.open_parents = source.instrument_open_parents_after;
    instrument.open_children = source.instrument_open_children_after;
    for (std::size_t index{}; index < source.child_count; ++index) {
        const RecoveredChildReservation& source_child = source.children[index];
        VenueSlot& venue = impl_->venues[target.children[index].venue_index];
        if (venue.tx_credit_generation != source_child.tx_credit_generation) {
            venue.tx_credit_generation = source_child.tx_credit_generation;
            venue.reported_normal_tx_credits =
                source_child.reported_normal_tx_credits;
            venue.reported_cancel_tx_credits =
                source_child.reported_cancel_tx_credits;
            venue.reserved_normal_tx_credits = 0U;
            venue.reserved_cancel_tx_credits = 0U;
        }
        if (venue.throttle_generation != source_child.throttle_generation) {
            venue.throttle_generation = source_child.throttle_generation;
            venue.reported_throttle_credits =
                source_child.reported_throttle_credits;
            venue.reserved_throttle_credits = 0U;
        }
        venue.outstanding = source.venue_outstanding_after[index];
        venue.reserved_normal_tx_credits +=
            source_child.normal_tx_credit_delta;
        venue.reserved_cancel_tx_credits +=
            source_child.cancel_tx_credit_delta;
        venue.reserved_throttle_credits +=
            source_child.throttle_credit_delta;
        if (!source_child.reconciled) {
            ++impl_->unreconciled_children;
        }
    }
    Impl::refresh_recovered_parent(target);
    impl_->last_started_attempt = std::max(impl_->last_started_attempt, maximum_attempt);
    impl_->touch_parent_slot(parent_slot);
    impl_->archive_for_reuse(impl_->parents[parent_slot]);
    impl_->sync_parent_slot_index_before_overwrite(parent_slot);
    impl_->parents[parent_slot] = target;
    impl_->sync_parent_slot_index_after_write(parent_slot);
    ++impl_->active_parents;
    impl_->next_child_order_id = std::max(
        impl_->next_child_order_id, maximum_child + 1U);
    impl_->next_dispatch_attempt_id = std::max(
        impl_->next_dispatch_attempt_id, maximum_attempt + 1U);
    ++impl_->state_generation;
    return RecoveryImportStatus::Imported;
}

RecoveryAccountingStatus RouteKernel::apply_recovered_fill(
    const ParentOrderId parent,
    const ChildOrderId child,
    const std::uint64_t dispatch_attempt_id,
    const Quantity filled_quantity) noexcept {
    if (!impl_ || !impl_->recovery_only) {
        return RecoveryAccountingStatus::NotRecoveryOnly;
    }
    if (!parent || !child || dispatch_attempt_id == 0U || !filled_quantity) {
        return RecoveryAccountingStatus::InvalidQuantity;
    }
    const std::size_t parent_slot = impl_->parent_slot(parent);
    if (parent_slot == kInvalidIndex) {
        return RecoveryAccountingStatus::ParentNotFound;
    }
    Impl::ParentReservation& parent_record = impl_->parents[parent_slot];
    Impl::Reservation* reservation = nullptr;
    for (std::size_t index{}; index < parent_record.child_count; ++index) {
        if (parent_record.children[index].child == child) {
            reservation = &parent_record.children[index];
            break;
        }
    }
    if (reservation == nullptr || reservation->released) {
        return RecoveryAccountingStatus::ChildNotFound;
    }
    if (reservation->dispatch_attempt_id != dispatch_attempt_id) {
        return RecoveryAccountingStatus::AttemptMismatch;
    }
    if (filled_quantity > reservation->quantity) {
        return RecoveryAccountingStatus::InvalidQuantity;
    }
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return RecoveryAccountingStatus::GenerationExhausted;
    }
    InstrumentSlot& instrument =
        impl_->instruments[parent_record.instrument_index];
    VenueSlot& venue = impl_->venues[reservation->venue_index];
    const bool terminal = filled_quantity == reservation->quantity;
    if (terminal) {
        const auto child_location = impl_->child_index.find(reservation->child);
        const auto wire_location =
            impl_->wire_identity_index.find(reservation->wire_identity_key);
        if (!child_location || !wire_location ||
            *child_location != *wire_location) {
            return RecoveryAccountingStatus::InvariantViolation;
        }
    }
    if (instrument.outstanding < filled_quantity ||
        venue.outstanding < filled_quantity ||
        (terminal &&
         (instrument.open_children == 0U ||
          (parent_record.released_count + 1U == parent_record.child_count &&
           (instrument.open_parents == 0U || impl_->active_parents == 0U))))) {
        return RecoveryAccountingStatus::InvariantViolation;
    }
    impl_->touch_parent_slot(parent_slot);
    instrument.outstanding = *checked_subtract(
        instrument.outstanding, filled_quantity);
    venue.outstanding = *checked_subtract(venue.outstanding, filled_quantity);
    reservation->quantity = *checked_subtract(
        reservation->quantity, filled_quantity);
    reservation->filled.units += filled_quantity.units;
    parent_record.live.filled.units += filled_quantity.units;
    if (terminal) reservation->state = ChildState::Filled;
    if (terminal) {
        --instrument.open_children;
        if (!impl_->child_index.erase(reservation->child)) {
            return RecoveryAccountingStatus::InvariantViolation;
        }
        if (!impl_->wire_identity_index.erase(
                reservation->wire_identity_key)) {
            return RecoveryAccountingStatus::InvariantViolation;
        }
        reservation->released = true;
        ++parent_record.released_count;
        if (!reservation->reconciled) {
            --impl_->unreconciled_children;
            reservation->reconciled = true;
        }
        if (parent_record.released_count == parent_record.child_count) {
            --instrument.open_parents;
            --impl_->active_parents;

        }
    }
    Impl::refresh_recovered_parent(parent_record);
    ++impl_->state_generation;
    return RecoveryAccountingStatus::Applied;
}

RecoveryAccountingStatus RouteKernel::note_recovered_cancel(
    const ParentOrderId parent,
    const ChildOrderId child,
    const std::uint64_t prior_dispatch_attempt_id,
    const std::uint64_t cancel_dispatch_attempt_id,
    const std::uint64_t client_request_id,
    const std::uint64_t client_sequence,
    const std::uint64_t client_session_epoch) noexcept {
    if (!impl_ || !impl_->recovery_only) {
        return RecoveryAccountingStatus::NotRecoveryOnly;
    }
    if (prior_dispatch_attempt_id == 0U || cancel_dispatch_attempt_id == 0U ||
        cancel_dispatch_attempt_id <= prior_dispatch_attempt_id ||
        client_request_id == 0U || client_sequence == 0U ||
        client_session_epoch == 0U) {
        return RecoveryAccountingStatus::InvariantViolation;
    }
    const std::size_t parent_slot = impl_->parent_slot(parent);
    if (parent_slot == kInvalidIndex) {
        return RecoveryAccountingStatus::ParentNotFound;
    }
    Impl::ParentReservation& parent_record = impl_->parents[parent_slot];
    for (std::size_t index{}; index < parent_record.child_count; ++index) {
        Impl::Reservation& reservation = parent_record.children[index];
        if (reservation.child != child || reservation.released) {
            continue;
        }
        if (reservation.cancel_pending) {
            return reservation.pending_client_request_id == client_request_id &&
                    reservation.pending_client_sequence == client_sequence &&
                    reservation.pending_client_session_epoch ==
                        client_session_epoch &&
                    reservation.pending_cancel_attempt_id ==
                        cancel_dispatch_attempt_id
                ? RecoveryAccountingStatus::AlreadyApplied
                : RecoveryAccountingStatus::InvariantViolation;
        }
        if (reservation.last_dispatch_attempt_id !=
            prior_dispatch_attempt_id) {
            return RecoveryAccountingStatus::AttemptMismatch;
        }
        if (impl_->state_generation ==
                std::numeric_limits<std::uint64_t>::max() ||
            reservation.ownership_generation ==
                std::numeric_limits<std::uint64_t>::max() ||
            cancel_dispatch_attempt_id ==
                std::numeric_limits<std::uint64_t>::max()) {
            return RecoveryAccountingStatus::GenerationExhausted;
        }
        impl_->touch_parent_slot(parent_slot);
        reservation.cancel_pending = true;
        reservation.state = ChildState::CancelPending;
        reservation.dispatch_kind = adapters::DispatchAttemptKind::Cancel;
        Impl::refresh_recovered_parent(parent_record);
        reservation.pending_client_request_id = client_request_id;
        reservation.pending_client_sequence = client_sequence;
        reservation.pending_client_session_epoch = client_session_epoch;
        reservation.pending_cancel_attempt_id = cancel_dispatch_attempt_id;
        reservation.last_dispatch_attempt_id = cancel_dispatch_attempt_id;
        ++reservation.ownership_generation;
        impl_->next_dispatch_attempt_id = std::max(
            impl_->next_dispatch_attempt_id,
            cancel_dispatch_attempt_id + 1U);
        ++impl_->state_generation;
        return RecoveryAccountingStatus::Applied;
    }
    return RecoveryAccountingStatus::ChildNotFound;
}

RecoveryAccountingStatus RouteKernel::reconcile_recovered_child(
    const ParentOrderId parent,
    const ChildOrderId child,
    const std::uint64_t dispatch_attempt_id,
    const RecoveredChildDisposition disposition) noexcept {
    if (!impl_ || !impl_->recovery_only) {
        return RecoveryAccountingStatus::NotRecoveryOnly;
    }
    if (disposition != RecoveredChildDisposition::Working &&
        disposition != RecoveredChildDisposition::Terminal) {
        return RecoveryAccountingStatus::InvariantViolation;
    }
    const std::size_t parent_slot = impl_->parent_slot(parent);
    if (parent_slot == kInvalidIndex) {
        return RecoveryAccountingStatus::ParentNotFound;
    }
    Impl::ParentReservation& parent_record = impl_->parents[parent_slot];
    Impl::Reservation* reservation = nullptr;
    for (std::size_t index{}; index < parent_record.child_count; ++index) {
        if (parent_record.children[index].child == child) {
            reservation = &parent_record.children[index];
            break;
        }
    }
    if (reservation == nullptr || reservation->released) {
        return RecoveryAccountingStatus::ChildNotFound;
    }
    if (reservation->dispatch_attempt_id != dispatch_attempt_id) {
        return RecoveryAccountingStatus::AttemptMismatch;
    }
    if (disposition == RecoveredChildDisposition::Working) {
        if (reservation->reconciled) {
            return RecoveryAccountingStatus::AlreadyApplied;
        }
        if (impl_->state_generation ==
            std::numeric_limits<std::uint64_t>::max() ||
            impl_->unreconciled_children == 0U) {
            return RecoveryAccountingStatus::GenerationExhausted;
        }
        impl_->touch_parent_slot(parent_slot);
        reservation->reconciled = true;
        reservation->state = reservation->cancel_pending ? ChildState::CancelPending : ChildState::Working;
        Impl::refresh_recovered_parent(parent_record);
        --impl_->unreconciled_children;
        ++impl_->state_generation;
        return RecoveryAccountingStatus::Applied;
    }

    InstrumentSlot& instrument =
        impl_->instruments[parent_record.instrument_index];
    VenueSlot& venue = impl_->venues[reservation->venue_index];
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return RecoveryAccountingStatus::GenerationExhausted;
    }
    if (instrument.outstanding < reservation->quantity ||
        venue.outstanding < reservation->quantity ||
        !impl_->child_index.find(reservation->child) ||
        !impl_->wire_identity_index.find(reservation->wire_identity_key) ||
        instrument.open_children == 0U ||
        (parent_record.released_count + 1U == parent_record.child_count &&
         (instrument.open_parents == 0U || impl_->active_parents == 0U)) ||
        (!reservation->reconciled && impl_->unreconciled_children == 0U)) {
        return RecoveryAccountingStatus::InvariantViolation;
    }
    impl_->touch_parent_slot(parent_slot);
    instrument.outstanding = *checked_subtract(
        instrument.outstanding, reservation->quantity);
    venue.outstanding = *checked_subtract(
        venue.outstanding, reservation->quantity);
    --instrument.open_children;
    reservation->quantity = Quantity{};
    if (!impl_->child_index.erase(reservation->child)) {
        return RecoveryAccountingStatus::InvariantViolation;
    }
    if (!impl_->wire_identity_index.erase(reservation->wire_identity_key)) {
        return RecoveryAccountingStatus::InvariantViolation;
    }
    reservation->released = true;
    reservation->state = ChildState::Canceled;
    if (!reservation->reconciled) {
        --impl_->unreconciled_children;
        reservation->reconciled = true;
    }
    ++parent_record.released_count;
    if (parent_record.released_count == parent_record.child_count) {
        --instrument.open_parents;
        --impl_->active_parents;
    }
    Impl::refresh_recovered_parent(parent_record);
    ++impl_->state_generation;
    return RecoveryAccountingStatus::Applied;
}

bool RouteKernel::restore_recovery_kernel_state(
    const RecoveryKernelState state) noexcept {
    if (!impl_ || !impl_->recovery_only || state.state_generation == 0U ||
        state.identifiers.next_child_order_id == 0U ||
        state.identifiers.next_dispatch_attempt_id == 0U ||
        state.identifiers.next_child_order_id < impl_->next_child_order_id ||
        state.identifiers.next_dispatch_attempt_id <
            impl_->next_dispatch_attempt_id) {
        return false;
    }
    impl_->state_generation = state.state_generation;
    impl_->next_child_order_id = state.identifiers.next_child_order_id;
    impl_->next_dispatch_attempt_id =
        state.identifiers.next_dispatch_attempt_id;
    return true;
}

bool RouteKernel::restore_recovery_venue_credit_state(
    const RecoveryVenueCreditState& state) noexcept {
    if (!impl_ || !impl_->recovery_only || !state.found || !state.venue ||
        state.tx_credit_generation == 0U ||
        state.throttle_generation == 0U ||
        state.reserved_normal_tx_credits >
            state.reported_normal_tx_credits ||
        state.reserved_cancel_tx_credits >
            state.reported_cancel_tx_credits ||
        state.reserved_throttle_credits >
            state.reported_throttle_credits) {
        return false;
    }
    VenueSlot* const venue = impl_->find_venue(state.venue);
    if (venue == nullptr) {
        return false;
    }
    if ((venue->tx_credit_generation == state.tx_credit_generation &&
         (venue->reserved_normal_tx_credits >
              state.reserved_normal_tx_credits ||
          venue->reserved_cancel_tx_credits >
              state.reserved_cancel_tx_credits)) ||
        (venue->throttle_generation == state.throttle_generation &&
         venue->reserved_throttle_credits >
             state.reserved_throttle_credits)) {
        return false;
    }
    venue->tx_credit_generation = state.tx_credit_generation;
    venue->throttle_generation = state.throttle_generation;
    venue->reported_normal_tx_credits = state.reported_normal_tx_credits;
    venue->reported_cancel_tx_credits = state.reported_cancel_tx_credits;
    venue->reported_throttle_credits = state.reported_throttle_credits;
    venue->reserved_normal_tx_credits = state.reserved_normal_tx_credits;
    venue->reserved_cancel_tx_credits = state.reserved_cancel_tx_credits;
    venue->reserved_throttle_credits = state.reserved_throttle_credits;
    return true;
}

bool RouteKernel::complete_recovery() noexcept {
    if (!impl_ || !impl_->recovery_only ||
        impl_->unreconciled_children != 0U) {
        return false;
    }
    impl_->recovery_only = false;
    return true;
}

bool RouteKernel::set_kill_switch(const bool active) noexcept {
    if (!impl_) {
        return false;
    }
    if (impl_->kill_switch == active) {
        return true;
    }
    if (impl_->recovery_only && !active) {
        return false;
    }
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    impl_->kill_switch = active;
    ++impl_->state_generation;
    return true;
}

bool RouteKernel::set_routing_enabled(const bool enabled) noexcept {
    if (!impl_) {
        return false;
    }
    if (impl_->routing_enabled == enabled) {
        return true;
    }
    if (impl_->recovery_only && enabled) {
        return false;
    }
    if (impl_->state_generation == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    impl_->routing_enabled = enabled;
    ++impl_->state_generation;
    return true;
}

bool RouteKernel::kill_switch() const noexcept {
    return impl_ && impl_->kill_switch;
}

bool RouteKernel::routing_enabled() const noexcept {
    return impl_ && impl_->routing_enabled;
}

bool RouteKernel::recovery_only() const noexcept {
    return impl_ && impl_->recovery_only;
}

std::size_t RouteKernel::unreconciled_child_count() const noexcept {
    return impl_ ? impl_->unreconciled_children : 0U;
}

bool RouteKernel::execution_consistent() const noexcept {
    if (!impl_ || impl_->unreconciled_children != 0) return false;
    for (const auto& parent : impl_->parents) {
        if (parent.state != Impl::ParentSlotState::Occupied) continue;
        for (std::size_t i = 0; i < parent.child_count; ++i) {
            const auto& c = parent.children[i];
            if (c.pending_reports || c.dispatch_pending) return false;
            if (!c.released && c.state != ChildState::Working && c.state != ChildState::CancelPending)
                return false;
        }
    }
    return true;
}

RecoveryIdentifierState RouteKernel::recovery_identifiers() const noexcept {
    if (!impl_) {
        return {};
    }
    return RecoveryIdentifierState{
        impl_->next_child_order_id,
        impl_->next_dispatch_attempt_id,
    };
}

RecoveryVenueCreditState RouteKernel::recovery_venue_credit_state(
    const VenueId venue) const noexcept {
    RecoveryVenueCreditState output;
    output.venue = venue;
    if (!impl_) {
        return output;
    }
    const VenueSlot* const slot = impl_->find_venue(venue);
    if (slot == nullptr) {
        return output;
    }
    output.tx_credit_generation = slot->tx_credit_generation;
    output.throttle_generation = slot->throttle_generation;
    output.reported_normal_tx_credits = slot->reported_normal_tx_credits;
    output.reported_cancel_tx_credits = slot->reported_cancel_tx_credits;
    output.reported_throttle_credits = slot->reported_throttle_credits;
    output.reserved_normal_tx_credits = slot->reserved_normal_tx_credits;
    output.reserved_cancel_tx_credits = slot->reserved_cancel_tx_credits;
    output.reserved_throttle_credits = slot->reserved_throttle_credits;
    output.found = true;
    return output;
}

std::uint64_t RouteKernel::state_generation() const noexcept {
    return impl_ ? impl_->state_generation : 0U;
}

std::uint64_t RouteKernel::candidate_table_generation() const noexcept {
    return impl_ ? impl_->candidate_generation : 0U;
}

bool RouteKernel::publish_candidates(const CandidateTable& table) noexcept {
    if (!impl_ || table.generation() < impl_->candidate_generation ||
        table.entries().size() != impl_->candidate_set_count) return false;
    const bool replay = table.generation() == impl_->candidate_generation;
    // FibCompiler orders instruments and venues. Verify every slot before
    // publishing any change; active reservations retain their pinned values.
    for (std::size_t i{}; i < table.entries().size(); ++i) {
        const auto& supplied = table.entries()[i];
        const auto& current = impl_->candidate_sets[i];
        if (supplied.instrument != current.instrument ||
            supplied.candidates.size() != current.count) return false;
        for (std::size_t j{}; j < current.count; ++j) {
            const auto next = NumericCandidate::from(supplied.candidates[j]);
            if (next.venue != current.candidates[j].venue ||
                (replay && next != current.candidates[j])) return false;
        }
    }
    if (!replay) {
        if (impl_->transition_active && !impl_->candidate_sets_touched) {
            std::copy(
                impl_->candidate_sets.begin(),
                impl_->candidate_sets.end(),
                impl_->saved_candidate_sets.begin());
            impl_->candidate_sets_touched = true;
        }
        for (std::size_t i{}; i < table.entries().size(); ++i) {
            const auto& supplied = table.entries()[i];
            std::transform(supplied.candidates.begin(), supplied.candidates.end(),
                           impl_->candidate_sets[i].candidates.begin(), NumericCandidate::from);
        }
        impl_->candidate_generation = table.generation();
    }
    return true;
}

std::uint64_t RouteKernel::risk_generation() const noexcept {
    return impl_ ? impl_->configured_risk_generation : 0U;
}

std::size_t RouteKernel::active_parent_count() const noexcept {
    return impl_ ? impl_->active_parents : 0U;
}

std::size_t RouteKernel::completion_image_growth_bound() const noexcept {
    // Reserve room for a different ExecID on each remaining one-unit trade,
    // an acknowledgement and a separate terminal per live child. Each sparse
    // execution row has 11 scalars and up to 128 identity bytes. Allow framing
    // and changes to the packed active child, parent and credit counters.
    constexpr std::size_t execution_bytes = 224;
    constexpr std::size_t child_bytes = 1024 + execution_bytes;
    std::size_t growth{};
    const auto charge = [&](std::uint64_t count, std::size_t bytes) {
        if (count > (UINT32_MAX - growth) / bytes) growth = UINT32_MAX;
        else growth += static_cast<std::size_t>(count) * bytes;
    };
    for (const auto& p : impl_->parents) {
        if (p.state != Impl::ParentSlotState::Occupied) continue;
        for (std::size_t index = 0; index < p.child_count; ++index) {
            const auto& c = p.children[index];
            if (c.released) continue;
            charge(c.quantity.units, execution_bytes);
            charge(1, child_bytes);
            if (c.state == ChildState::Prepared || c.state == ChildState::DispatchStarted ||
                c.state == ChildState::PendingAcknowledgement) charge(1, execution_bytes);
        }
        if (!p.live.pending_replace) continue;
        const auto total = p.live.pending_replace->new_total_quantity.units;
        if (total > p.live.filled.units) charge(total - p.live.filled.units, execution_bytes);
        charge(impl_->maximum_aggressive_venues, child_bytes + execution_bytes);
    }
    return growth;
}

InstrumentRiskCounters RouteKernel::instrument_counters(
    const InstrumentId instrument) const noexcept {
    InstrumentRiskCounters output;
    if (!impl_) {
        return output;
    }
    const InstrumentSlot* slot = impl_->find_instrument(instrument);
    if (slot != nullptr) {
        output.found = true;
        output.gross_outstanding = slot->outstanding;
        output.open_parents = slot->open_parents;
        output.open_children = slot->open_children;
    }
    return output;
}

VenueRiskCounters RouteKernel::venue_counters(const VenueId venue) const noexcept {
    VenueRiskCounters output;
    if (!impl_) {
        return output;
    }
    const VenueSlot* slot = impl_->find_venue(venue);
    if (slot != nullptr) {
        output.found = true;
        output.outstanding = slot->outstanding;
        output.reserved_normal_tx_credits =
            slot->reserved_normal_tx_credits;
        output.reserved_cancel_tx_credits =
            slot->reserved_cancel_tx_credits;
        output.reserved_throttle_credits =
            slot->reserved_throttle_credits;
    }
    return output;
}

#include "route_kernel_checkpoint.inc"

}  // namespace sorx::dataplane
