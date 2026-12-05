#include "../src/persistence/transition_journal.hpp"
#include "../src/persistence/state_delta.hpp"

#include <cassert>
#include <cstdio>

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

} // namespace

int main() {
    exercise_ring();
    recover_deltas();
    state_delta_edits_and_validation();
    standalone_recovery_base();
}
