#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../src/persistence/transition_journal.hpp"
#include "../src/persistence/state_delta.hpp"
#include "../src/embedded_forwarder.hpp"
#include "sorx/route_rib.hpp"
#include "sorx/support/crc32c.hpp"
#include "sorx/support/endian_io.hpp"

#include <cassert>
#include <cstdio>
#include <memory>
#include <string>

namespace {
using namespace sorx::persistence;
using namespace sorx::recorder;

RecordInput record(std::uint8_t value) {
    return {9, 1, value, ByteBuffer(200, static_cast<std::byte>(value))};
}

void exercise_ring() {
    std::vector<std::byte> medium(8 * kRingFramSlotBytes);
    const JournalHeader header{1, {}, "split"};
    auto open = [&](bool recover) {
        return std::make_unique<RingFramCommitLog>(medium, 3, 1, recover);
    };
    {
        auto backend = open(false);
        auto* const slots = backend.get();
        TransitionJournal store{{}, header, std::move(backend)};
        assert(store.replay().records.empty());
        auto item = record(1);
        std::array records{RecordView{item.type, item.version, 1, item.payload}};
        const auto first = store.append_batch(records, DurabilityLane::Normal, true);
        assert(first.batch_id == 1 && slots->durable_high_water() == 3);
        try {
            (void)store.append_batch(records, DurabilityLane::Normal, true);
            assert(false);
        } catch (const TransitionCapacityExceeded&) {
            assert(slots->durable_high_water() == 3);  // Preflight wrote no fragments.
        }
        for (std::uint8_t i = 2; i <= 8; ++i) {
            item = record(i);
            records[0] = {item.type, item.version, i, item.payload};
            const auto lane = (i % 2 == 0) ? DurabilityLane::Cancel : DurabilityLane::Normal;
            assert(store.append_batch(records, lane, true).batch_id == i);
        }
        assert(slots->tear_slot_for_testing(slots->durable_high_water()));
    }
    {
        TransitionJournal restored{{}, header, open(true)};
        const auto replay = restored.replay();
        assert(replay.last_batch_id == 7 && replay.last_record_id == 7);
        assert(replay.records.size() == 1 && replay.records[0].payload == record(7).payload);
    }
    {
        TransitionJournal wrong{{}, JournalHeader{1, {}, "other"}, open(true)};
        try {
            (void)wrong.replay();
            assert(false);
        } catch (const IncompatibleJournal&) {}
    }
}

void recover_deltas() {
    std::vector<std::byte> medium(16 * kRingFramSlotBytes);
    auto open = [&](bool recover) {
        return std::make_unique<RingFramCommitLog>(medium, 1, 1, recover);
    };
    const JournalHeader header{1, {}, "delta-replay"};
    {
        auto backend = open(false);
        auto* slots = backend.get();
        TransitionJournal store{{}, header, std::move(backend)};
        (void)store.replay();
        for (std::uint8_t i = 1; i <= 4; ++i) {
            const auto payload = record(i).payload;
            const std::array views{RecordView{9, 1, i, payload}, RecordView{10, 1, i, {}}};
            assert(store.append_batch(views, DurabilityLane::Normal, i == 1 || i == 4).batch_id == i);
        }
        // Cut the prospective replacement base's marker. Its predecessor and
        // every intermediate committed delta must still be readable.
        assert(slots->tear_slot_for_testing(slots->durable_high_water()));
    }
    TransitionJournal store{{}, header, open(true)};
    const auto result = store.replay();
    assert(result.last_batch_id == 3 && result.records.size() == 6);
    for (std::size_t i = 0; i < result.records.size(); ++i) {
        const auto& r = result.records[i];
        assert(r.record_id == i + 1 && r.batch_id == i / 2 + 1);
        assert(r.type == 9 + i % 2 && r.core_ingress_sequence == r.batch_id);
    }
}
void state_delta_edits_and_validation() {
    using Image = std::vector<std::byte>;
    StateDeltaEncoder encoder;
    Image base(128 * 1024);
    std::uint32_t random = 17;
    for (auto& byte : base) {
        random = random * 1664525U + 1013904223U;
        byte = static_cast<std::byte>(random >> 24);
    }
    auto next = base;
    next[230] ^= std::byte{1};
    next.erase(next.begin() + 105'009, next.begin() + 105'115);
    next[61'500] ^= std::byte{4};
    next.insert(next.begin() + 10'733, 170, std::byte{0xfa});
    next.back() ^= std::byte{8};

    Image patch;
    patch.reserve(512);
    const auto* const storage = patch.data();
    assert(encoder.encode(base, next, patch));
    assert(patch.data() == storage && patch.size() < 400U);
    std::printf("shifted history %zu bytes, delta %zu bytes\n", base.size(), patch.size());
    Image restored = base;
    assert(apply_state_delta(restored, patch, restored) && restored == next);

    auto unchanged = next;
    assert(!apply_state_delta(next, patch, unchanged) && unchanged == next);
    const auto original = patch;
    patch[16] ^= std::byte{0x80};
    assert(!apply_state_delta(base, patch, unchanged) && unchanged == next);
    patch = original;
    patch.pop_back();
    assert(!apply_state_delta(base, patch, unchanged) && unchanged == next);
    patch = original;
    patch.push_back(std::byte{0});
    assert(!apply_state_delta(base, patch, unchanged) && unchanged == next);

    Image too_small;
    too_small.reserve(32);
    assert(!encoder.encode(base, next, too_small) && too_small.empty());
    Image empty;
    assert(encoder.encode(base, empty, patch) && apply_state_delta(base, patch, unchanged) && unchanged.empty());
    Image literal(32, std::byte{0x55});
    assert(encoder.encode(empty, literal, patch) && apply_state_delta(empty, patch, unchanged) && unchanged == literal);

    // A scalar crossing a word boundary consumes exactly two fixed records.
    base.resize(32'771);
    next = base;
    next[15] ^= std::byte{1};
    next[16] ^= std::byte{2};
    next.back() ^= std::byte{4};
    assert(encoder.encode_words(base, next, patch) && patch.size() == 20 + 12 + 12 + 7);
    restored = base;
    assert(apply_state_delta(restored, patch, restored) && restored == next);
    const auto words = patch;
    patch[35] = patch[23]; // duplicate offset at the second word
    assert(!apply_state_delta(base, patch, restored) && restored == next);
    patch = words;
    patch[23] ^= std::byte{2}; // unaligned
    assert(!apply_state_delta(base, patch, restored) && restored == next);
    patch = words;
    patch.pop_back();
    assert(!apply_state_delta(base, patch, restored) && restored == next);
    assert(!encoder.encode_words(base, literal, patch) && patch.empty());
    assert(!encoder.encode_words(base, next, too_small) && too_small.empty());
    assert(encoder.encode_words(base, base, patch) && patch.size() == 20);

    // Check round trips over mixed sparse overwrites, insertions and deletes,
    // including the ambiguous repeated bytes that canonical integer fields contain.
    patch.reserve(100'000);
    base.resize(24'000);
    for (std::size_t i = 0; i < base.size(); ++i)
        if ((i % 16) != 0) base[i] = std::byte{};
    for (std::size_t i = 0; i < 32; ++i) {
        next = base;
        const auto start = 1 + (379U * i) % 4000U;
        next.insert(next.begin() + start, i * 7U, std::byte{0xae});
        next.erase(next.begin() + 12'000, next.begin() + 12'000 + i * 9U);
        next[next.size() / 2] ^= static_cast<std::byte>(i);
        assert(encoder.encode(base, next, patch) && patch.size() < 512);
        assert(apply_state_delta(base, patch, restored) && restored == next);
    }
}

void standalone_recovery_base() {
    using Image = std::vector<std::byte>;
    Image image(64'000);
    for (std::size_t i = 7; i < image.size(); i += 8)
        image[i] = static_cast<std::byte>((i / 8U) % 251U);
    StateDeltaEncoder encoder;
    Image packed;
    packed.reserve(image.size());
    const auto* scratch = packed.data();
    assert(encoder.encode_base(image, packed) && packed.data() == scratch && packed.size() < image.size() / 2);
    std::printf("standalone scalar base %zu bytes, packed %zu bytes\n", image.size(), packed.size());
    Image restored = packed;
    assert(decode_state_base(restored, restored) && restored == image);
    const auto saved = packed;
    packed.back() ^= std::byte{1};
    assert(!decode_state_base(packed, restored) && restored == image);
    packed = saved;
    packed.resize(packed.size() - 1);
    assert(!decode_state_base(packed, restored) && restored == image);
    packed = saved;
    packed[4] = std::byte{255};
    assert(!decode_state_base(packed, restored) && restored == image);
    packed = saved;
    packed.push_back(std::byte{0});
    assert(!decode_state_base(packed, restored) && restored == image);
    Image empty;
    assert(encoder.encode_base(empty, packed) && packed.size() == 12);
    assert(decode_state_base(packed, restored) && restored.empty());
    const Image all_zero(1000);
    assert(encoder.encode_base(all_zero, packed) && packed.size() < 16);
    assert(decode_state_base(packed, restored) && restored == all_zero);
    const Image single_zero(1);
    assert(encoder.encode_base(single_zero, packed));
    assert(decode_state_base(packed, restored) && restored == single_zero);
    Image literal(64, std::byte{0x41});
    literal[12] = std::byte{};
    assert(encoder.encode_base(literal, packed) && packed.size() > literal.size());
    assert(decode_state_base(packed, restored) && restored == literal);
    Image too_small;
    too_small.reserve(12);
    assert(!encoder.encode_base(image, too_small) && too_small.empty());
}

std::vector<std::byte> make_test_sxrs_prefix(
    const std::uint16_t version = 3U,
    const std::uint64_t rib_rev = 1U,
    const std::uint64_t fib_gen = 1U) {
    std::vector<std::byte> prefix(31U);
    sorx::support::put_be32(prefix.data(), 0x53585253U);
    sorx::support::put_be16(prefix.data() + 4U, version);
    sorx::support::put_be64(prefix.data() + 6U, rib_rev);
    sorx::support::put_be64(prefix.data() + 14U, fib_gen);
    sorx::support::put_be32(prefix.data() + 22U, 1U);
    sorx::support::put_be32(prefix.data() + 26U, 1U);
    prefix[30U] = std::byte{static_cast<std::uint8_t>(sorx::AdminState::Up)};
    return prefix;
}

std::vector<std::byte> make_full_sxrs_oracle(
    const std::span<const std::byte> prefix,
    const sorx::detail::EmbeddedForwarder& core) {
    std::vector<std::byte> out;
    out.reserve(prefix.size() + 4U + core.maximum_saved_state_size());
    out.insert(out.end(), prefix.begin(), prefix.end());
    const std::size_t len_pos = out.size();
    out.resize(len_pos + 4U);
    core.save_state_into(out);
    const auto core_len = static_cast<std::uint32_t>(out.size() - (len_pos + 4U));
    sorx::support::put_be32(out.data() + len_pos, core_len);
    return out;
}

void segmented_incremental_delta_and_packed_base() {
    using namespace sorx;
    RouteConfig r{
        VenueId{1U}, InstrumentId{7U}, "VENUE_1", "ALPHA", "ALPHA_1",
        *RationalConversion::create(1U, 1U), *RationalConversion::create(1U, 1U),
        VenueCapabilities{true, true}, Quantity{100U}, 1U, 1U, 10U, AdminState::Up};
    RouteRib rib;
    std::vector<RouteValidationError> errors;
    assert(rib.replace_all({r}, errors));
    FibCompiler compiler;
    const auto fib = compiler.compile(rib);

    CoreConfiguration cfg;
    cfg.maximum_aggressive_venues = 1U;
    cfg.risk.generation = 1U;
    cfg.capacities.parents = 4U;
    cfg.capacities.completed_parents = 32U;
    cfg.capacities.archived_children = 32U;
    cfg.capacities.executions = 64U;
    cfg.algorithms.push_back({InstrumentId{7U}, RoutingAlgorithm::PricePriority});
    cfg.risk.instruments.push_back({
        InstrumentId{7U}, true, Quantity{100U}, Quantity{100U},
        Notional{100'000U}, Notional{100'000U}, Price{1U}, Price{1'000U},
        16U, 16U, Quantity{1'000U}});
    cfg.risk.venues.push_back({VenueId{1U}, true, Quantity{1'000U}});

    detail::EmbeddedForwarder core(cfg, fib);
    core.set_egress_credits(VenueId{1U}, 16U, 16U);

    const auto prefix = make_test_sxrs_prefix(3U, rib.revision(), fib->generation());
    const auto& rk = core.route_kernel();
    IncrementalCapacities caps{};
    caps.max_head_bytes = core.maximum_active_head_size() + prefix.size() + 32U;
    caps.parent_slot_capacity = rk.parent_slot_capacity();
    caps.archived_child_capacity = cfg.capacities.archived_children;
    caps.completed_parent_capacity = cfg.capacities.completed_parents;
    caps.logical_execution_capacity = cfg.capacities.executions;
    caps.execution_table_capacity = rk.execution_table_slot_capacity();
    caps.max_account_risk_bytes = 64U;

    IncrementalStateTracker tracker;
    tracker.reserve(caps);
    assert(tracker.initialized() && !tracker.has_committed_state());

    const std::size_t max_state = core.maximum_saved_state_size() + prefix.size() + 64U;
    std::vector<std::byte> head_scratch, slot_scratch, delta, packed_base, proj_sxrs, comm_sxrs;
    head_scratch.reserve(caps.max_head_bytes);
    slot_scratch.reserve(IncrementalStateTracker::kMaxRawParentSlotBytes + 64U);
    delta.reserve(max_state);
    packed_base.reserve(max_state);
    proj_sxrs.reserve(max_state);
    comm_sxrs.reserve(max_state);

    const auto* delta_ptr = delta.data();
    const auto* packed_ptr = packed_base.data();
    const auto* proj_ptr = proj_sxrs.data();
    const auto* comm_ptr = comm_sxrs.data();

    auto stage_current_transition = [&](const bool first_batch, const bool starts_new = false) {
        head_scratch.clear();
        core.save_active_head_into(head_scratch);
        tracker.begin_stage(
            prefix,
            head_scratch,
            static_cast<std::uint32_t>(rk.transition_archived_base()),
            static_cast<std::uint32_t>(rk.transition_completed_base()));
        for (const std::size_t slot : rk.dirty_parent_slots()) {
            slot_scratch.clear();
            rk.save_parent_slot_into(slot, slot_scratch);
            assert(tracker.stage_parent_slot(slot, slot_scratch));
        }
        for (std::size_t i = rk.transition_archived_base(); i < rk.archived_child_count(); ++i) {
            slot_scratch.clear();
            rk.save_archived_range_into(i, i + 1U, slot_scratch);
            assert(tracker.stage_archived_child(slot_scratch));
        }
        for (std::size_t i = rk.transition_completed_base(); i < rk.completed_parent_count(); ++i) {
            slot_scratch.clear();
            rk.save_completed_range_into(i, i + 1U, slot_scratch);
            assert(tracker.stage_completed_parent(slot_scratch));
        }
        for (const std::size_t slot : rk.dirty_execution_slots()) {
            slot_scratch.clear();
            rk.save_execution_slot_into(slot, slot_scratch);
            assert(tracker.stage_execution_slot(slot, slot_scratch));
        }
        if (first_batch) {
            slot_scratch.clear();
            rk.save_account_risk_into(slot_scratch);
            assert(tracker.stage_account_risk(slot_scratch));
        }
        assert(tracker.finalize_stage(starts_new, delta));
        assert(delta.data() == delta_ptr);

        assert(tracker.materialize_projected_sxrs(proj_sxrs));
        assert(proj_sxrs.data() == proj_ptr);
        assert(proj_sxrs.size() == tracker.projected_raw_sxrs_bytes());
        const auto oracle = make_full_sxrs_oracle(prefix, core);
        assert(proj_sxrs == oracle);

        assert(tracker.materialize_projected_packed_base(packed_base));
        assert(packed_base.data() == packed_ptr);
        assert(packed_base.size() == tracker.projected_packed_base_bytes());

        std::vector<std::byte> decoded_base;
        assert(decode_state_base(packed_base, decoded_base));
        assert(decoded_base == oracle);
    };

    std::uint64_t seq = 1U;
    std::uint64_t obs = 100U;

    // Step 1: initial session + book + gate base establishment
    core.begin_transition();
    assert(core.apply_borrowed({seq++, OrderEntrySessionEvent{VenueId{1U}, 1U, OrderEntryState::Ready}, obs++}).command_accepted);
    stage_current_transition(true);
    assert(delta.empty());  // No delta before first committed base
    const auto initial_packed_base = packed_base;
    tracker.commit_stage();
    core.commit_transition();
    assert(tracker.has_committed_state());

    SegmentedRuntimeImage replay_acc;
    assert(replay_acc.load_packed_base(initial_packed_base, 3U) == BaseLoadStatus::Ok);
    assert(replay_acc.load_packed_base(initial_packed_base, 2U) == BaseLoadStatus::IncompatibleVersion);

    md::BookView bv;
    bv.venue = VenueId{1U};
    bv.channel = ChannelId{1U};
    bv.profile = ProfileId{1U};
    bv.instrument = InstrumentId{7U};
    bv.feed_session_epoch = 1U;
    bv.recovery_generation = 1U;
    bv.view_generation = 1U;
    bv.last_applied_sequence = 10U;
    bv.next_sequence = 11U;
    bv.local_receive_time_ns = 50U;
    bv.local_publication_time_ns = 51U;
    bv.feed_state = MarketDataState::Live;
    bv.trading_state = InstrumentState::Trading;
    assert(bv.push_bid({Price{99}, Quantity{50U}, 1U}));
    assert(bv.push_ask({Price{100}, Quantity{50U}, 1U}));
    CandidateRuntimeView rv{
        VenueId{1U}, 1U, bv, MarketDataState::Live, OrderEntryState::Ready,
        EgressState::Ready, InstrumentState::Trading, true, true, true};

    std::vector<std::vector<std::byte>> recorded_deltas;
    auto commit_and_record = [&](const CoreEvent& ev, const bool starts_new = false) {
        core.begin_transition();
        const auto tx = core.apply_borrowed(ev);
        assert(tx.command_accepted);
        std::string wire;
        ChildOrderId child{};
        if (!tx.effects.empty()) {
            if (const auto* n = std::get_if<DispatchNewEffect>(&tx.effects.front())) {
                wire = n->intent.wire_order_id;
                child = n->intent.child;
            }
        }
        stage_current_transition(false, starts_new);
        assert(!delta.empty());
        recorded_deltas.push_back(delta);
        assert(replay_acc.apply_delta(delta, 3U));
        tracker.commit_stage();
        core.commit_transition();

        assert(tracker.materialize_committed_sxrs(comm_sxrs));
        assert(comm_sxrs.data() == comm_ptr);
        const auto oracle = make_full_sxrs_oracle(prefix, core);
        assert(comm_sxrs == oracle);

        std::vector<std::byte> replayed_sxrs;
        assert(replay_acc.materialize_sxrs(replayed_sxrs));
        assert(replayed_sxrs == oracle);
        return std::pair{child, wire};
    };

    commit_and_record({seq++, RuntimeViewPublishedEvent{InstrumentId{7U}, rv}, obs++});
    commit_and_record({seq++, RoutingGateEvent{true}, obs++});

    // Drive 7 full IOC order lifecycles across a 4-slot parent table so slots wrap
    // and recycle into archived + completed, plus executions populate sparse slots.
    for (std::uint64_t ord_id = 1U; ord_id <= 7U; ++ord_id) {
        const auto [child, wire] = commit_and_record(
            {seq++,
             ParentSubmitEvent{ParentOrder{
                 ParentOrderId{ord_id}, InstrumentId{7U}, Side::Buy,
                 Quantity{2U}, Price{100}, RoutingIntent::AggressiveIOC}},
             obs++});
        commit_and_record(
            {seq++,
             DispatchStartedEvent{
                 child, adapters::DispatchAttemptKind::New, 0U, VenueId{1U}, 1U, wire},
             obs++},
            true);
        adapters::LocalDispatchResult acc{};
        acc.child = child;
        acc.state = adapters::LocalDispatchState::AcceptedLocally;
        acc.kind = adapters::DispatchAttemptKind::New;
        acc.attempt_id = core.snapshot().last_dispatch_attempt_id;
        acc.venue = VenueId{1U};
        acc.session_epoch = 1U;
        acc.wire_order_id = wire;
        commit_and_record({seq++, LocalDispatchEvent{std::move(acc)}, obs++});

        adapters::NormalizedExecutionReport part{};
        part.venue = VenueId{1U};
        part.session_epoch = 1U;
        part.wire_order_id = wire;
        part.execution_id = "PART-" + std::to_string(ord_id);
        part.durable_report_key = part.execution_id;
        part.kind = adapters::ExecutionKind::Trade;
        part.status = adapters::NormalizedOrderStatus::PartiallyFilled;
        part.last_quantity = Quantity{1U};
        part.last_price = Price{100};
        part.cumulative_quantity = Quantity{1U};
        part.leaves_quantity = Quantity{1U};
        commit_and_record({seq++, ExecutionReportEvent{std::move(part)}, obs++});

        adapters::NormalizedExecutionReport fill{};
        fill.venue = VenueId{1U};
        fill.session_epoch = 1U;
        fill.wire_order_id = wire;
        fill.execution_id = "FILL-" + std::to_string(ord_id);
        fill.durable_report_key = fill.execution_id;
        fill.kind = adapters::ExecutionKind::Trade;
        fill.status = adapters::NormalizedOrderStatus::Filled;
        fill.last_quantity = Quantity{1U};
        fill.last_price = Price{100};
        fill.cumulative_quantity = Quantity{2U};
        fill.leaves_quantity = Quantity{};
        commit_and_record({seq++, ExecutionReportEvent{std::move(fill)}, obs++});
    }

    assert(rk.completed_parent_count() == 3U);
    assert(rk.archived_child_count() == 3U);
    assert(rk.occupied_execution_count() == 14U);

    // Verify seed_from_sxrs round-trip and apply_state_delta compatibility with SRD2.
    const auto final_oracle = make_full_sxrs_oracle(prefix, core);
    IncrementalStateTracker seeded;
    seeded.reserve(caps);
    assert(seeded.seed_from_sxrs(final_oracle, 3U));
    std::vector<std::byte> seeded_sxrs;
    seeded_sxrs.reserve(max_state);
    assert(seeded.materialize_committed_sxrs(seeded_sxrs) && seeded_sxrs == final_oracle);

    // Fail-closed corruption tests on SBP2 and SRD2.
    auto bad_base = packed_base;
    bad_base.back() ^= std::byte{0x01};  // Corrupt SBP2 CRC32C
    SegmentedRuntimeImage check_img;
    assert(check_img.load_packed_base(bad_base, 3U) == BaseLoadStatus::Corrupt);
    std::vector<std::byte> tmp_out;
    assert(!decode_state_base(bad_base, tmp_out));

    bad_base = packed_base;
    bad_base.pop_back();  // Truncated SBP2
    assert(check_img.load_packed_base(bad_base, 3U) == BaseLoadStatus::Corrupt);

    // Re-load clean initial base and replay up to the last delta so we can fuzz the last SRD2 delta.
    assert(check_img.load_packed_base(initial_packed_base, 3U) == BaseLoadStatus::Ok);
    for (std::size_t i = 0; i + 1U < recorded_deltas.size(); ++i) {
        assert(check_img.apply_delta(recorded_deltas[i], 3U));
    }
    std::vector<std::byte> pre_last_sxrs;
    assert(check_img.materialize_sxrs(pre_last_sxrs));

    const auto clean_last_delta = recorded_deltas.back();
    assert(clean_last_delta.size() < 512U);  // O(delta) payload remains compact!

    // 1. Corrupt SRD2 footer CRC32C
    {
        auto corrupt = clean_last_delta;
        corrupt.back() ^= std::byte{0x80};
        assert(!check_img.apply_delta(corrupt, 3U));
    }
    // 2. Truncate SRD2 delta
    {
        auto truncated = clean_last_delta;
        truncated.pop_back();
        assert(!check_img.apply_delta(truncated, 3U));
    }
    // 3. Mismatch prev_head_crc32c (offset 4) and re-sign SRD2 CRC32C
    {
        auto bad_prev = clean_last_delta;
        bad_prev[4] ^= std::byte{0x01};
        const std::uint32_t new_crc =
            sorx::support::crc32c(std::span<const std::byte>{bad_prev}.first(bad_prev.size() - 4U));
        sorx::support::put_be32(bad_prev.data() + bad_prev.size() - 4U, new_crc);
        assert(!check_img.apply_delta(bad_prev, 3U));
    }
    // 4. Mismatch base_archived_count (offset 16) and re-sign SRD2 CRC32C
    {
        auto bad_arch = clean_last_delta;
        sorx::support::put_be32(bad_arch.data() + 16U, 999U);
        const std::uint32_t new_crc =
            sorx::support::crc32c(std::span<const std::byte>{bad_arch}.first(bad_arch.size() - 4U));
        sorx::support::put_be32(bad_arch.data() + bad_arch.size() - 4U, new_crc);
        assert(!check_img.apply_delta(bad_arch, 3U));
    }
    // 5. Mismatch base_completed_count (offset 20) and re-sign SRD2 CRC32C
    {
        auto bad_comp = clean_last_delta;
        sorx::support::put_be32(bad_comp.data() + 20U, 999U);
        const std::uint32_t new_crc =
            sorx::support::crc32c(std::span<const std::byte>{bad_comp}.first(bad_comp.size() - 4U));
        sorx::support::put_be32(bad_comp.data() + bad_comp.size() - 4U, new_crc);
        assert(!check_img.apply_delta(bad_comp, 3U));
    }
    // Verify check_img was left completely uncorrupted after all failed delta attempts!
    std::vector<std::byte> still_clean_sxrs;
    assert(check_img.materialize_sxrs(still_clean_sxrs) && still_clean_sxrs == pre_last_sxrs);
    assert(check_img.apply_delta(clean_last_delta, 3U));
    assert(check_img.materialize_sxrs(still_clean_sxrs) && still_clean_sxrs == final_oracle);

    // Also verify apply_state_delta directly applies SRD2 deltas onto raw SXRS bytes.
    std::vector<std::byte> via_apply_state_delta;
    assert(apply_state_delta(pre_last_sxrs, clean_last_delta, via_apply_state_delta));
    assert(via_apply_state_delta == final_oracle);

    // Verify TransitionJournal O(1) *_with_base_bytes overloads match full_records overloads.
    std::vector<std::byte> ring_bytes(64U * kRingFramSlotBytes);
    const JournalHeader jhdr{1U, {}, "preflight-parity"};
    TransitionJournal tj{{}, jhdr, std::make_unique<RingFramCommitLog>(ring_bytes, 8U, 4U, false)};
    const std::array<std::byte, 48U> dummy_audit{};
    const std::vector<std::byte> dummy_base(900U, std::byte{0x2a});
    const std::array<std::byte, 64U> dummy_delta{};
    const std::array<RecordView, 2U> full_recs{{
        {10U, 2U, 1U, dummy_audit},
        {2002U, 3U, 1U, dummy_base},
    }};
    const std::array<RecordView, 2U> delta_recs{{
        {10U, 2U, 1U, dummy_audit},
        {2001U, 3U, 1U, dummy_delta},
    }};
    const auto audit_only = std::span<const RecordView>{full_recs}.first(1U);
    assert(tj.can_append(full_recs, DurabilityLane::Normal, 2U, true, 0U) ==
           tj.can_append_with_base_bytes(audit_only, dummy_base.size(), DurabilityLane::Normal, 2U, true, 0U));
    assert(tj.can_admit_new(full_recs, 2U, 512U, 0U) ==
           tj.can_admit_new_with_base_bytes(audit_only, dummy_base.size(), 2U, 512U, 0U));
    (void)tj.append_batch(full_recs, DurabilityLane::Normal, true);
    assert(tj.should_refresh_base(full_recs, delta_recs, DurabilityLane::Normal, 2U, 2U, 512U) ==
           tj.should_refresh_base_with_base_bytes(
               audit_only, dummy_base.size(), delta_recs, DurabilityLane::Normal, 2U, 2U, 512U));
}

} // namespace

int main() {
    try {
        exercise_ring();
        recover_deltas();
        state_delta_edits_and_validation();
        standalone_recovery_base();
        segmented_incremental_delta_and_packed_base();
    } catch (const std::exception& ex) {
        std::printf("UNCAUGHT EXCEPTION: %s\n", ex.what());
        std::fflush(stdout);
        return 2;
    }
}
