#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/persistence/journal.hpp"
#include "../src/persistence/transition_journal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <malloc.h>
#endif

namespace {

thread_local std::size_t allocations{};

void free_aligned(void* memory) noexcept {
#ifdef _WIN32
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

}  // namespace

void* operator new(std::size_t size) {
    ++allocations;
    if (void* memory = std::malloc(size ? size : 1)) return memory;
    throw std::bad_alloc{};
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

void* operator new(std::size_t size, std::align_val_t align) {
    ++allocations;
    const auto alignment = static_cast<std::size_t>(align);
#ifdef _WIN32
    if (void* memory = _aligned_malloc(size ? size : 1, alignment)) return memory;
#else
    void* memory = nullptr;
    if (posix_memalign(&memory, alignment, size ? size : 1) == 0) return memory;
#endif
    throw std::bad_alloc{};
}
void* operator new[](std::size_t size, std::align_val_t align) { return ::operator new(size, align); }
void operator delete(void* memory, std::align_val_t) noexcept { free_aligned(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { free_aligned(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { free_aligned(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { free_aligned(memory); }

namespace {

using sorx::persistence::BatchCommit;
using sorx::persistence::ByteBuffer;
using sorx::persistence::CanonicalReader;
using sorx::persistence::CanonicalWriter;
using sorx::persistence::Checkpoint;
using sorx::persistence::CheckpointStore;
using sorx::persistence::IncompatibleJournal;
using sorx::persistence::Journal;
using sorx::persistence::JournalCorruption;
using sorx::persistence::JournalHeader;
using sorx::persistence::JournalLockError;
using sorx::persistence::RecordInput;

class TempDirectory final {
public:
    TempDirectory() {
        static std::atomic<std::uint64_t> sequence{0};
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto base = std::filesystem::temp_directory_path();

        for (std::uint64_t attempt = 0; attempt != 100; ++attempt) {
            path_ = base / ("sorx-journal-tests-" + std::to_string(stamp) + "-"
                            + std::to_string(sequence.fetch_add(1)) + "-"
                            + std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) {
                return;
            }
            if (error && error != std::errc::file_exists) {
                throw std::runtime_error("unable to create journal test directory: "
                                         + error.message());
            }
        }

        throw std::runtime_error("unable to allocate a unique journal test directory");
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

[[nodiscard]] ByteBuffer bytes(std::string_view text) {
    ByteBuffer result;
    result.reserve(text.size());
    for (const unsigned char value : text) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

[[nodiscard]] std::string text(const ByteBuffer& value) {
    std::string result;
    result.reserve(value.size());
    for (const std::byte byte : value) {
        result.push_back(static_cast<char>(std::to_integer<unsigned char>(byte)));
    }
    return result;
}

[[nodiscard]] JournalHeader make_header(std::string account = "account-A") {
    JournalHeader header;
    header.schema_version = 17;
    header.account_context = std::move(account);
    for (std::size_t index = 0; index != header.route_critical_hash.size(); ++index) {
        header.route_critical_hash[index] = static_cast<std::byte>((index * 13U + 7U) & 0xffU);
    }
    return header;
}

[[nodiscard]] RecordInput make_record(
    std::uint16_t type,
    std::uint16_t version,
    std::uint64_t ingress_sequence,
    std::string_view payload) {
    return RecordInput{type, version, ingress_sequence, bytes(payload)};
}

template <typename Exception, typename Callable>
void expect_throws(Callable&& callable) {
    bool caught = false;
    try {
        std::invoke(std::forward<Callable>(callable));
    } catch (const Exception&) {
        caught = true;
    }
    assert(caught);
}

void append_bytes(const std::filesystem::path& path, std::string_view data) {
    std::ofstream output(path, std::ios::binary | std::ios::app);
    assert(output.is_open());
    output.write(data.data(), static_cast<std::streamsize>(data.size()));
    output.flush();
    assert(output.good());
}

void flip_unique_sequence(const std::filesystem::path& path, std::string_view marker) {
    std::ifstream input(path, std::ios::binary);
    assert(input.is_open());
    const std::vector<char> contents(
        (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>{});
    assert(!input.bad());

    const auto first = std::search(contents.begin(), contents.end(), marker.begin(), marker.end());
    assert(first != contents.end());
    const auto second = std::search(first + 1, contents.end(), marker.begin(), marker.end());
    assert(second == contents.end());
    const auto offset = static_cast<std::streamoff>(std::distance(contents.begin(), first));
    const char replacement = static_cast<char>(*first ^ 0x01);

    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    assert(file.is_open());
    file.seekp(offset);
    file.write(&replacement, 1);
    file.flush();
    assert(file.good());
}

void test_canonical_encoding_and_crc32c() {
    CanonicalWriter writer;
    writer.write_u8(0x5aU);
    writer.write_u16(0x1234U);
    writer.write_u32(0x89abcdefU);
    writer.write_u64(0x0123456789abcdefULL);
    writer.write_bool(true);
    writer.write_string("sorx");

    const ByteBuffer encoded = std::move(writer).take();
    assert(encoded.size() == 1U + 2U + 4U + 8U + 1U + 4U + 4U);
    assert(std::to_integer<unsigned int>(encoded[0]) == 0x5aU);
    assert(std::to_integer<unsigned int>(encoded[1]) == 0x12U);
    assert(std::to_integer<unsigned int>(encoded[2]) == 0x34U);

    CanonicalReader reader(encoded);
    assert(reader.read_u8() == 0x5aU);
    assert(reader.read_u16() == 0x1234U);
    assert(reader.read_u32() == 0x89abcdefU);
    assert(reader.read_u64() == 0x0123456789abcdefULL);
    assert(reader.read_bool());
    assert(reader.read_string() == "sorx");
    reader.require_end();

    const ByteBuffer check = bytes("123456789");
    assert(sorx::persistence::crc32c(check) == 0xe3069283U);
}

void test_commit_and_replay(const std::filesystem::path& path) {
    const JournalHeader header = make_header();
    {
        Journal journal(path, header);
        const std::array<RecordInput, 2> records{
            make_record(11, 1, 400, "alpha"),
            make_record(12, 3, 401, "beta")};
        const auto batch_start = std::filesystem::file_size(path);
        const auto before_allocations = allocations;
        const BatchCommit commit = journal.append_batch(records);
        assert(allocations == before_allocations);
        // Independently encoded v1 prefix, two record frames (including their
        // payload CRCs), and footer with its batch CRC.
        constexpr std::string_view expected =
            "534f525842434831000000950001000000000000000000010000000200000059"
            "0000002d000b00010000000000000001000000000000000100000000000001900000000578d92f81616c706861"
            "0000002c000c000300000000000000020000000000000001000000000000019100000004f443cbb962657461"
            "534f5258434d54310000000000000001000000020000005909aeefba";
        std::ifstream input(path, std::ios::binary);
        input.seekg(static_cast<std::streamoff>(batch_start));
        std::string actual;
        constexpr char hex[] = "0123456789abcdef";
        for (char value; input.get(value);) {
            const auto byte = static_cast<unsigned char>(value);
            actual.push_back(hex[byte >> 4]);
            actual.push_back(hex[byte & 15]);
        }
        assert(input.eof() && actual == expected);
        assert(commit.batch_id == 1);
        assert(commit.first_record_id == 1);
        assert(commit.last_record_id == 2);
        assert(commit.record_count == 2);
        assert(journal.next_record_id() == 3);
        assert(journal.next_batch_id() == 2);

        const auto replay = journal.replay();
        assert(replay.records.size() == 2);
        assert(replay.records[0].type == 11);
        assert(replay.records[0].version == 1);
        assert(replay.records[0].record_id == 1);
        assert(replay.records[0].batch_id == 1);
        assert(replay.records[0].core_ingress_sequence == 400);
        assert(text(replay.records[0].payload) == "alpha");
        assert(replay.records[1].record_id == 2);
        assert(replay.records[1].core_ingress_sequence == 401);
        assert(text(replay.records[1].payload) == "beta");
        assert(replay.next_record_id == 3);
        assert(replay.next_batch_id == 2);
        assert(replay.ignored_trailing_bytes == 0);
    }

    JournalHeader incompatible = header;
    ++incompatible.schema_version;
    expect_throws<IncompatibleJournal>([&] { Journal wrong(path, incompatible); });
}

void test_append_validates_before_writing(const std::filesystem::path& path) {
    Journal journal(path, make_header());
    std::array records{
        RecordInput{11, 1, 1, ByteBuffer(16000, std::byte{0xa5})},
        RecordInput{12, 0, 2, {}}};
    const auto before_bytes = std::filesystem::file_size(path);
    expect_throws<sorx::persistence::EncodingError>([&] { (void)journal.append_batch(records); });
    assert(std::filesystem::file_size(path) == before_bytes);
    assert(journal.next_record_id() == 1 && journal.next_batch_id() == 1);
    records.back().version = 1;
    const auto before_allocations = allocations;
    const auto committed = journal.append_batch(records);
    assert(allocations == before_allocations);
    assert(committed.record_count == 2 && committed.first_record_id == 1);
    const auto replay = journal.replay();
    assert(replay.records.size() == 2);
    assert(replay.records[0].payload == records[0].payload && replay.records[1].payload.empty());
}

void test_torn_tail_is_ignored_and_removed(const std::filesystem::path& path) {
    const JournalHeader header = make_header("torn-tail-account");
    {
        Journal journal(path, header);
        const std::array<RecordInput, 1> records{make_record(1, 1, 90, "durable")};
        (void)journal.append_batch(records);
    }

    append_bytes(path, std::string_view{"SORXBCH1\x00\x00\x00", 11});
    const auto torn_size = std::filesystem::file_size(path);

    {
        Journal recovered(path, header);
        assert(recovered.recovered_trailing_bytes() == 11);
        assert(std::filesystem::file_size(path) + 11 == torn_size);
        const auto replay = recovered.replay();
        assert(replay.records.size() == 1);
        assert(replay.ignored_trailing_bytes == 0);
        assert(text(replay.records.front().payload) == "durable");

        const std::array<RecordInput, 1> records{make_record(2, 1, 91, "after-recovery")};
        const auto commit = recovered.append_batch(records);
        assert(commit.batch_id == 2);
        assert(commit.first_record_id == 2);
    }

    {
        Journal reopened(path, header);
        const auto replay = reopened.replay();
        assert(replay.records.size() == 2);
        assert(replay.records[1].record_id == 2);
        assert(text(replay.records[1].payload) == "after-recovery");
    }

    // Even with the entire payload present, a torn commit footer authorizes nothing.
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
    Journal missing_footer(path, header);
    const auto surviving = missing_footer.replay();
    assert(surviving.records.size() == 1 && text(surviving.records[0].payload) == "durable");
    assert(missing_footer.next_record_id() == 2 && missing_footer.next_batch_id() == 2);
}

void test_middle_corruption_is_rejected(const std::filesystem::path& path) {
    const JournalHeader header = make_header("corruption-account");
    constexpr std::string_view first_marker = "FIRST-BATCH-PAYLOAD-UNIQUE";
    {
        Journal journal(path, header);
        const std::array<RecordInput, 1> first{make_record(8, 1, 1000, first_marker)};
        const std::array<RecordInput, 1> second{
            make_record(9, 1, 1001, "SECOND-BATCH-PAYLOAD-UNIQUE")};
        (void)journal.append_batch(first);
        (void)journal.append_batch(second);
    }

    flip_unique_sequence(path, first_marker);
    expect_throws<JournalCorruption>([&] { Journal corrupted(path, header); });
}

void test_exclusive_process_lock(const std::filesystem::path& path) {
    const JournalHeader header = make_header("lock-account");
    Journal owner(path, header);
    expect_throws<JournalLockError>([&] { Journal contender(path, header); });
}

void test_checkpoint_round_trip_and_validation(const std::filesystem::path& path) {
    const JournalHeader header = make_header("checkpoint-account");
    assert(!CheckpointStore::read(path, header).has_value());

    const Checkpoint first{73, 21, bytes("CHECKPOINT-PAYLOAD-UNIQUE")};
    CheckpointStore::write_atomic(path, header, first);
    assert(!std::filesystem::exists(path.string() + ".tmp"));
    auto loaded = CheckpointStore::read(path, header);
    assert(loaded.has_value());
    assert(loaded->last_record_id == 73);
    assert(loaded->last_batch_id == 21);
    assert(text(loaded->payload) == "CHECKPOINT-PAYLOAD-UNIQUE");

    const Checkpoint replacement{88, 25, bytes("replacement")};
    CheckpointStore::write_atomic(path, header, replacement);
    loaded = CheckpointStore::read(path, header);
    assert(loaded.has_value());
    assert(loaded->last_record_id == 88);
    assert(loaded->last_batch_id == 25);
    assert(text(loaded->payload) == "replacement");

    JournalHeader incompatible = header;
    incompatible.route_critical_hash[3] ^= std::byte{0x80};
    expect_throws<IncompatibleJournal>([&] { (void)CheckpointStore::read(path, incompatible); });

    flip_unique_sequence(path, "replacement");
    expect_throws<JournalCorruption>([&] { (void)CheckpointStore::read(path, header); });
}

void test_monotonic_id_recovery(const std::filesystem::path& path) {
    const JournalHeader header = make_header("id-account");
    {
        Journal journal(path, header);
        const std::array<RecordInput, 2> first{
            make_record(1, 1, 1, "one"), make_record(1, 1, 2, "two")};
        const std::array<RecordInput, 1> second{make_record(1, 1, 3, "three")};
        (void)journal.append_batch(first);
        (void)journal.append_batch(second);
        assert(journal.next_record_id() == 4);
        assert(journal.next_batch_id() == 3);
    }

    {
        Journal recovered(path, header);
        assert(recovered.next_record_id() == 4);
        assert(recovered.next_batch_id() == 3);
        const std::array<RecordInput, 2> third{
            make_record(2, 7, 4, "four"), make_record(2, 7, 5, "five")};
        const auto commit = recovered.append_batch(third);
        assert(commit.batch_id == 3);
        assert(commit.first_record_id == 4);
        assert(commit.last_record_id == 5);
    }

    Journal final_recovery(path, header);
    const auto replay = final_recovery.replay();
    assert(replay.records.size() == 5);
    assert(replay.last_record_id == 5);
    assert(replay.last_batch_id == 3);
    assert(replay.next_record_id == 6);
    assert(replay.next_batch_id == 4);
    for (std::size_t index = 0; index != replay.records.size(); ++index) {
        assert(replay.records[index].record_id == index + 1U);
    }
}

void test_bounded_transition_refresh_and_lane_preflight() {
    using namespace sorx::recorder;
    using namespace sorx::persistence;
    constexpr std::size_t per_fragment = kRingFramSlotPayloadBytes - 1;
    constexpr std::size_t record_bytes = 16;
    constexpr std::size_t slots = 16;
    std::vector<std::byte> medium(slots * kRingFramSlotBytes);
    auto backend = std::make_unique<RingFramCommitLog>(medium, 2, 2, false);
    auto* metadata = backend.get();
    TransitionJournal store{{}, make_header(), std::move(backend)};
    const ByteBuffer full_payload(3 * per_fragment - record_bytes, std::byte{1});
    const ByteBuffer delta_payload(per_fragment - record_bytes, std::byte{2});
    const std::array full{RecordView{1, 1, 1, full_payload}};
    const std::array delta{RecordView{2, 1, 1, delta_payload}};
    const auto before = allocations;
    assert(store.should_refresh_base(full, delta, DurabilityLane::Normal));
    assert(store.can_append(full, DurabilityLane::Normal));
    assert(store.append_batch(full, DurabilityLane::Normal, true).batch_id == 1);
    assert(metadata->metadata().protected_normal_records == 4);
    assert(TransitionJournal::slots_for_records(full) == 4 && TransitionJournal::slots_for_records(delta) == 2);
    assert(TransitionJournal::slots_for_payload(1, delta_payload.size()) == 2);
    assert(TransitionJournal::slots_for_payload(1, delta_payload.size() + 1) == 3);
    assert(TransitionJournal::slots_for_payload(1, UINT32_MAX) == 0);
    // Eight normal slots are free. Spending a pair on a normal delta would
    // break a seven-slot promise, while a sealed replacement frees its predecessor.
    assert(!store.can_append(delta, DurabilityLane::Normal, 7));
    assert(store.can_append(delta, DurabilityLane::Cancel, 7));
    assert(store.can_append(full, DurabilityLane::Normal, 7, true));
    assert(store.should_refresh_base(full, delta, DurabilityLane::Normal, 7));
    std::uint64_t id = 1;
    while (!store.should_refresh_base(full, delta, DurabilityLane::Normal)) {
        assert(id < slots && store.can_append(delta, DurabilityLane::Normal));
        assert(store.append_batch(delta, DurabilityLane::Normal, false).batch_id == ++id);
    }
    assert(id > 1 && metadata->metadata().acknowledged_through == 0);
    const auto previous = metadata->metadata().durable_high_water;
    assert(store.can_append(full, DurabilityLane::Normal));
    assert(store.append_batch(full, DurabilityLane::Normal, true).batch_id == ++id);
    assert(metadata->metadata().acknowledged_through == previous);
    assert(metadata->metadata().protected_normal_records == 4);
    assert(allocations == before);
}

void test_new_admission_keeps_two_terminal_images() {
    using namespace sorx::recorder;
    using namespace sorx::persistence;
    constexpr auto fragment = kRingFramSlotPayloadBytes - 1;
    std::vector<std::byte> medium(16 * kRingFramSlotBytes);
    TransitionJournal store{{}, make_header(), std::make_unique<RingFramCommitLog>(medium, 2, 2, false)};
    const ByteBuffer payload(3 * fragment - 16, std::byte{1});
    const std::array full{RecordView{1, 1, 1, payload}};
    const std::array delta{RecordView{2, 1, 2, {}}};
    (void)store.append_batch(full, DurabilityLane::Normal, true);
    // Twelve normal slots exactly cover two five-slot terminal images and two dispatch holds.
    assert(store.can_admit_new(full, 2, fragment));
    assert(!store.can_admit_new(full, 2, fragment + 1));
    assert(!store.can_admit_new(full, 0, SIZE_MAX));
    (void)store.append_batch(delta, DurabilityLane::Normal, false);
    assert(store.should_refresh_base(full, delta, DurabilityLane::Cancel, 2, 2, 2 * fragment));
    (void)store.append_batch(delta, DurabilityLane::Normal, false);
    (void)store.append_batch(delta, DurabilityLane::Normal, false);
    assert(store.can_append(delta, DurabilityLane::Normal));
    assert(!store.can_admit_new(full, 0, 0));
}

void test_torn_base_keeps_prior_dispatch_capacity() {
    using namespace sorx::recorder;
    using namespace sorx::persistence;
    constexpr auto fragment = kRingFramSlotPayloadBytes - 1;
    std::vector<std::byte> medium(16 * kRingFramSlotBytes);
    const auto header = make_header();
    const ByteBuffer payload(3 * fragment - 16, std::byte{1});
    const std::array base{RecordView{1, 1, 1, payload}};
    {
        auto backend = std::make_unique<RingFramCommitLog>(medium, 2, 2, false);
        auto* slots = backend.get();
        TransitionJournal store{{}, header, std::move(backend)};
        (void)store.append_batch(base, DurabilityLane::Normal, true);
        // The sealed replacement can support seven holds. Before its marker,
        // three fragments share the ring with the original four-slot base.
        assert(!store.can_append(base, DurabilityLane::Normal, 7, true, 6));
        assert(store.can_append(base, DurabilityLane::Normal, 7, true, 5));
        assert(store.append_batch(base, DurabilityLane::Normal, true).batch_id == 2);
        assert(slots->tear_slot_for_testing(slots->durable_high_water()));
    }
    TransitionJournal reopened{{}, header, std::make_unique<RingFramCommitLog>(medium, 2, 2, true)};
    assert(reopened.replay().last_batch_id == 1);
    const ByteBuffer dispatch_payload(4 * fragment - 16, std::byte{3});
    const std::array dispatch{RecordView{3, 1, 2, dispatch_payload}};
    assert(TransitionJournal::slots_for_records(dispatch) == 5);
    assert(reopened.can_append(dispatch, DurabilityLane::Normal));
    assert(reopened.append_batch(dispatch, DurabilityLane::Normal, false).batch_id == 2);
    const auto recovered = reopened.replay();
    assert(recovered.records.size() == 2 && recovered.records.back().payload == dispatch_payload);
}

void test_critical_compaction_preserves_lane_headroom() {
    using namespace sorx::recorder;
    using namespace sorx::persistence;
    constexpr auto fragment = kRingFramSlotPayloadBytes - 1;
    std::vector<std::byte> medium(16 * kRingFramSlotBytes);
    TransitionJournal store{{}, make_header(), std::make_unique<RingFramCommitLog>(medium, 2, 2, false)};
    const ByteBuffer initial(3 * fragment - 16, std::byte{1});
    const ByteBuffer large(8 * fragment - 16, std::byte{2});
    const std::array base{RecordView{1, 1, 1, initial}};
    const std::array large_base{RecordView{1, 1, 2, large}};
    const std::array delta{RecordView{2, 1, 2, {}}};
    (void)store.append_batch(base, DurabilityLane::Normal, true);
    assert(store.can_append(large_base, DurabilityLane::Cancel, 0, true));
    assert(!store.should_refresh_base(large_base, delta, DurabilityLane::Cancel));
    (void)store.append_batch(delta, DurabilityLane::Normal, false);
    (void)store.append_batch(delta, DurabilityLane::Normal, false);
    assert(store.should_refresh_base(base, delta, DurabilityLane::Cancel));
    (void)store.append_batch(base, DurabilityLane::Cancel, true);
    assert(store.can_append(large_base, DurabilityLane::Normal));
}

void test_reserved_normal_dispatch_does_not_require_a_second_base() {
    using namespace sorx::recorder;
    using namespace sorx::persistence;
    constexpr auto fragment = kRingFramSlotPayloadBytes - 1;
    std::vector<std::byte> medium(16 * kRingFramSlotBytes);
    TransitionJournal store{{}, make_header(), std::make_unique<RingFramCommitLog>(medium, 2, 2, false)};
    const ByteBuffer payload(9 * fragment - 16, std::byte{1});
    const std::array full{RecordView{1, 1, 1, payload}};
    const std::array delta{RecordView{2, 1, 2, {}}};
    assert(store.can_append(full, DurabilityLane::Normal, 2, true));
    (void)store.append_batch(full, DurabilityLane::Normal, true);
    assert(!store.can_append(delta, DurabilityLane::Normal, 2));
    assert(!store.can_append(full, DurabilityLane::Normal, 0, true));
    assert(store.can_append(delta, DurabilityLane::Normal));
    assert(!store.should_refresh_base(full, delta, DurabilityLane::Normal));
    assert(store.append_batch(delta, DurabilityLane::Normal, false).batch_id == 2);
    assert(store.can_append(delta, DurabilityLane::Cancel) && store.can_append(delta, DurabilityLane::Reconciliation));
}

void test_reserved_transition_lanes_at_normal_capacity() {
    using namespace sorx::recorder;
    using namespace sorx::persistence;
    constexpr auto fragment = kRingFramSlotPayloadBytes - 1;
    constexpr std::size_t record_header = 16;
    constexpr std::size_t normal_slots = 12;
    std::vector<std::byte> medium((normal_slots + 4) * kRingFramSlotBytes);
    const auto header = make_header();
    const ByteBuffer base_payload((normal_slots - 1) * fragment - record_header, std::byte{4});
    const ByteBuffer payload(fragment - 2 * record_header, std::byte{5});
    const ByteBuffer too_large(payload.size() + 1, std::byte{6});
    const std::array full{RecordView{1, 1, 1, base_payload}};
    const std::array delta{RecordView{2, 1, 2, payload}, RecordView{3, 1, 2, {}}};
    const std::array extra_byte{RecordView{2, 1, 2, too_large}, RecordView{3, 1, 2, {}}};
    {
        auto backend = std::make_unique<RingFramCommitLog>(medium, 2, 2, false);
        auto* slots = backend.get();
        TransitionJournal store{{}, header, std::move(backend)};
        assert(store.can_append(full, DurabilityLane::Normal));
        assert(!store.can_append(full, DurabilityLane::Normal, 1, true));
        assert(store.append_batch(full, DurabilityLane::Normal, true).batch_id == 1);
        assert(!store.can_append(delta, DurabilityLane::Normal));
        assert(store.should_refresh_base(full, delta, DurabilityLane::Normal));
        assert(!store.can_append(full, DurabilityLane::Normal));
        const auto high = slots->metadata().durable_high_water;
        try {
            (void)store.append_batch(delta, DurabilityLane::Normal, false);
            assert(false);
        } catch (const TransitionCapacityExceeded&) {}
        assert(slots->metadata().durable_high_water == high);
        const auto before = allocations;
        assert(!store.can_append(extra_byte, DurabilityLane::Cancel));
        assert(store.can_append(delta, DurabilityLane::Cancel));
        assert(!store.should_refresh_base(full, delta, DurabilityLane::Cancel));
        assert(store.append_batch(delta, DurabilityLane::Cancel, false).batch_id == 2);
        assert(!store.can_append(delta, DurabilityLane::Cancel));
        assert(store.can_append(delta, DurabilityLane::Reconciliation));
        assert(store.append_batch(delta, DurabilityLane::Reconciliation, false).batch_id == 3);
        assert(!store.can_append(delta, DurabilityLane::Reconciliation));
        assert(slots->metadata().acknowledged_through == 0);
        assert(allocations == before);
    }
    TransitionJournal reopened{{}, header, std::make_unique<RingFramCommitLog>(medium, 2, 2, true)};
    const auto recovered = reopened.replay();
    assert(recovered.last_batch_id == 3 && recovered.records.size() == 5);
    assert(recovered.records[0].payload == base_payload && recovered.records[1].payload == payload &&
           recovered.records[3].payload == payload);
}

}  // namespace

int main() {
    test_bounded_transition_refresh_and_lane_preflight();
    test_new_admission_keeps_two_terminal_images();
    test_torn_base_keeps_prior_dispatch_capacity();
    test_critical_compaction_preserves_lane_headroom();
    test_reserved_normal_dispatch_does_not_require_a_second_base();
    test_reserved_transition_lanes_at_normal_capacity();
    test_canonical_encoding_and_crc32c();

    TempDirectory temporary;
    test_commit_and_replay(temporary.path() / "commit.journal");
    test_append_validates_before_writing(temporary.path() / "validate.journal");
    test_torn_tail_is_ignored_and_removed(temporary.path() / "torn.journal");
    test_middle_corruption_is_rejected(temporary.path() / "corrupt.journal");
    test_exclusive_process_lock(temporary.path() / "locked.journal");
    test_checkpoint_round_trip_and_validation(temporary.path() / "state.checkpoint");
    test_monotonic_id_recovery(temporary.path() / "ids.journal");
    return 0;
}

