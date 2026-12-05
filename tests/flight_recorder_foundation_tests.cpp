#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "sorx/fastpath/dispatch_pipeline.hpp"
#include "sorx/recorder/flight_recorder.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <new>
#include <span>
#include <string_view>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace {

std::atomic<bool> probe_armed{false};
std::atomic<std::size_t> probe_allocations{0U};

void record_probe_allocation() noexcept {
    if (probe_armed.load(std::memory_order_relaxed)) {
        probe_allocations.fetch_add(1U, std::memory_order_relaxed);
    }
}

[[nodiscard]] void* probe_allocate(const std::size_t size) {
    record_probe_allocation();
    if (void* const p = std::malloc(size == 0U ? 1U : size)) {
        return p;
    }
    throw std::bad_alloc{};
}

[[nodiscard]] void* probe_allocate_aligned(
    const std::size_t size,
    const std::size_t alignment) {
    record_probe_allocation();
#if defined(_MSC_VER)
    if (void* const p = _aligned_malloc(size == 0U ? 1U : size, alignment)) {
        return p;
    }
#else
    const std::size_t nonzero = size == 0U ? 1U : size;
    const std::size_t rounded =
        ((nonzero + alignment - 1U) / alignment) * alignment;
    if (void* const p = std::aligned_alloc(alignment, rounded)) {
        return p;
    }
#endif
    throw std::bad_alloc{};
}

void probe_deallocate_aligned(void* const p) noexcept {
#if defined(_MSC_VER)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

class AllocationScope final {
public:
    AllocationScope() noexcept {
        probe_allocations.store(0U, std::memory_order_relaxed);
        probe_armed.store(true, std::memory_order_relaxed);
    }
    ~AllocationScope() { probe_armed.store(false, std::memory_order_relaxed); }

    [[nodiscard]] std::size_t count() const noexcept {
        return probe_allocations.load(std::memory_order_relaxed);
    }
};

}  // namespace

void* operator new(const std::size_t size) { return probe_allocate(size); }
void* operator new[](const std::size_t size) { return probe_allocate(size); }

void operator delete(void* const p) noexcept { std::free(p); }
void operator delete[](void* const p) noexcept { std::free(p); }
void operator delete(void* const p, const std::size_t) noexcept {
    std::free(p);
}
void operator delete[](void* const p, const std::size_t) noexcept {
    std::free(p);
}

void* operator new(
    const std::size_t size,
    const std::align_val_t alignment) {
    return probe_allocate_aligned(size, static_cast<std::size_t>(alignment));
}

void* operator new[](
    const std::size_t size,
    const std::align_val_t alignment) {
    return probe_allocate_aligned(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* const p, const std::align_val_t) noexcept {
    probe_deallocate_aligned(p);
}

void operator delete[](void* const p, const std::align_val_t) noexcept {
    probe_deallocate_aligned(p);
}

void operator delete(
    void* const p,
    const std::size_t,
    const std::align_val_t) noexcept {
    probe_deallocate_aligned(p);
}

void operator delete[](
    void* const p,
    const std::size_t,
    const std::align_val_t) noexcept {
    probe_deallocate_aligned(p);
}

namespace {

using namespace sorx;
using namespace sorx::recorder;

[[nodiscard]] std::span<const std::byte> as_intent(
    const std::string_view text) noexcept {
    return std::as_bytes(std::span<const char>{text.data(), text.size()});
}

class CollectingSink final : public ICommitReplaySink {
public:
    bool on_commit(
        const CommitReceipt& receipt,
        const std::span<const std::byte> intent_bytes) noexcept override {
        if (count >= seqs.size()) {
            return false;
        }
        seqs[count] = receipt.commit_seq;
        producers[count] = receipt.producer_sequence;
        sizes[count] = intent_bytes.size();
        ++count;
        return true;
    }

    std::array<CommitSeq, 16U> seqs{};
    std::array<std::uint64_t, 16U> producers{};
    std::array<std::size_t, 16U> sizes{};
    std::size_t count{};
};

void test_crc_and_hot_path_128_byte_intent_budget() {
    constexpr std::string_view check = "123456789";
    assert(crc32c(as_intent(check)) == 0xe3069283U);

    static_assert(kHotPathCommitIntentMaxBytes == 128U);
    static_assert(
        fastpath::kOneChildDispatchIntentBytes <= kHotPathCommitIntentMaxBytes);
    static_assert(
        fastpath::kTwoChildDispatchIntentBytes <= kHotPathCommitIntentMaxBytes);
    static_assert(
        fastpath::kCancelCommitIntentBytes <= kHotPathCommitIntentMaxBytes);

    fastpath::DispatchCommitIntent two_child{};
    two_child.producer_sequence = 1U;
    two_child.leadership_epoch = 7U;
    two_child.configuration_generation = 11U;
    two_child.parent_order_id = 100U;
    two_child.account_id = 10U;
    two_child.client_id = 1U;
    two_child.instrument_id = 42U;
    two_child.side = Side::Buy;
    two_child.routing_intent = RoutingIntent::AggressiveIOC;
    two_child.parent_quantity_units = 10U;
    two_child.limit_price_units = 101;
    two_child.first_child_id = 500U;
    two_child.first_attempt_id = 600U;
    two_child.child_count = 2U;
    two_child.children[0U] = {1U, 4U, 0x11223344U};
    two_child.children[1U] = {2U, 6U, 0x55667788U};

    std::array<std::byte, kHotPathCommitIntentMaxBytes> buffer{};
    const std::size_t encoded_size =
        fastpath::encode_dispatch_commit_intent(two_child, buffer);
    assert(encoded_size == fastpath::kTwoChildDispatchIntentBytes);
    assert(encoded_size <= 128U);

    two_child.child_count = 1U;
    const std::size_t one_child_size =
        fastpath::encode_dispatch_commit_intent(two_child, buffer);
    assert(one_child_size == fastpath::kOneChildDispatchIntentBytes);
    assert(one_child_size <= 128U);
}

void test_in_memory_commit_log_reserved_lanes_and_zero_alloc() {
    InMemoryCommitLog log({5U, 1U, 1U, true});
    CommitReceipt r1{};
    CommitReceipt r2{};
    CommitReceipt r3{};
    {
        AllocationScope scope;
        assert(log.try_commit_sync(
                   DurabilityLane::Normal, 1U, 7U, 11U, as_intent("o1"), r1) ==
               CommitStatus::Committed);
        assert(log.try_commit_sync(
                   DurabilityLane::Normal, 2U, 7U, 11U, as_intent("o2"), r2) ==
               CommitStatus::Committed);
        assert(log.try_commit_sync(
                   DurabilityLane::Normal, 3U, 7U, 11U, as_intent("o3"), r3) ==
               CommitStatus::Committed);
        assert(scope.count() == 0U);
    }
    assert(r1.commit_seq == 1U && r2.commit_seq == 2U && r3.commit_seq == 3U);
    assert(log.durable_high_water() == 3U);

    // Normal lane saturated (3/3 used); reserved cancel & reconciliation slots remain free.
    CommitReceipt rejected{};
    assert(log.try_commit_sync(
               DurabilityLane::Normal, 4U, 7U, 11U, as_intent("o4"), rejected) ==
           CommitStatus::CapacityReserved);

    CommitReceipt cancel_receipt{};
    assert(log.try_commit_sync(
               DurabilityLane::Cancel,
               4U,
               7U,
               11U,
               as_intent("cancel"),
               cancel_receipt) == CommitStatus::Committed);
    assert(cancel_receipt.commit_seq == 4U);

    CommitReceipt recon_receipt{};
    assert(log.try_commit_sync(
               DurabilityLane::Reconciliation,
               5U,
               7U,
               11U,
               as_intent("recon"),
               recon_receipt) == CommitStatus::Committed);
    assert(recon_receipt.commit_seq == 5U);

    assert(log.try_commit_sync(
               DurabilityLane::Cancel, 6U, 7U, 11U, as_intent("c2"), rejected) ==
           CommitStatus::CapacityExhausted);

    CollectingSink sink;
    assert(log.replay({2U, 4U}, sink) == ReplayStatus::Ok);
    assert(sink.count == 3U);
    assert(sink.seqs[0] == 2U && sink.seqs[2] == 4U);

    // Acknowledge slot 1 -> normal lane recycles cleanly.
    assert(log.acknowledge(1U) == AcknowledgeStatus::Advanced);
    CommitReceipt recycled{};
    assert(log.try_commit_sync(
               DurabilityLane::Normal, 6U, 7U, 11U, as_intent("o6"), recycled) ==
           CommitStatus::Committed);
    assert(recycled.commit_seq == 6U);

    std::array<std::byte, 64U> read_buf{};
    std::size_t actual{};
    CommitReceipt read_receipt{};
    assert(log.read_intent(1U, read_buf, actual, read_receipt) ==
           ReadStatus::NotRetained);
    assert(log.read_intent(6U, read_buf, actual, read_receipt) ==
           ReadStatus::Ok);
    assert(actual == 2U);

    assert(log.corrupt_intent_for_testing(6U, 0U));
    assert(log.read_intent(6U, read_buf, actual, read_receipt) ==
           ReadStatus::Corrupt);
}

void test_ring_fram_commit_log_power_cut_recovery_and_torn_slot() {
    std::vector<std::byte> fram_chip(6U * kRingFramSlotBytes, std::byte{0});
    HashChainDigest expected_chain{};
    {
        RingFramCommitLog fram(fram_chip, 1U, 1U, false);
        std::array<std::byte, kHotPathCommitIntentMaxBytes> max_intent{};
        max_intent[0] = std::byte{0xABU};
        max_intent[127] = std::byte{0xCDU};

        CommitReceipt r1{};
        CommitReceipt r2{};
        CommitReceipt r3{};
        {
            AllocationScope scope;
            assert(fram.try_commit_sync(
                       DurabilityLane::Normal, 10U, 3U, 9U, max_intent, r1) ==
                   CommitStatus::Committed);
            assert(fram.try_commit_sync(
                       DurabilityLane::Cancel,
                       11U,
                       3U,
                       9U,
                       as_intent("fram-cancel"),
                       r2) == CommitStatus::Committed);
            assert(fram.try_commit_sync(
                       DurabilityLane::Normal,
                       12U,
                       3U,
                       9U,
                       as_intent("torn-tail"),
                       r3) == CommitStatus::Committed);
            assert(scope.count() == 0U);
        }
        assert(fram.durable_high_water() == 3U);
        expected_chain = r2.chain_hash;

        // Oversized (> 128 B) payload is rejected cleanly without corrupting FRAM.
        std::array<std::byte, 129U> too_big{};
        CommitReceipt bad{};
        assert(fram.try_commit_sync(
                   DurabilityLane::Normal, 13U, 3U, 9U, too_big, bad) ==
               CommitStatus::IntentTooLarge);

        // Simulate power cut mid-commit on slot 3 (begin_seq written, commit_seq torn).
        assert(fram.tear_slot_for_testing(3U));
        std::array<std::byte, 128U> check_buf{};
        std::size_t sz{};
        CommitReceipt check_rec{};
        assert(fram.read_intent(3U, check_buf, sz, check_rec) ==
               ReadStatus::Corrupt);
    }

    // Reopen FRAM buffer with recover_existing = true: slots 1..2 recover, torn slot 3 ignored.
    RingFramCommitLog recovered(fram_chip, 1U, 1U, true);
    assert(recovered.durable_high_water() == 2U);
    assert(recovered.metadata().latest_chain_hash == expected_chain);
    std::array<std::byte, 128U> payload{};
    std::size_t size{};
    CommitReceipt rec{};
    assert(recovered.read_intent(2U, payload, size, rec) == ReadStatus::Ok);
    assert(rec.lane == DurabilityLane::Cancel);
    assert(size == 11U);
}

void test_file_commit_log_wal_reopen_and_torn_tail() {
    const std::filesystem::path wal_path =
        std::filesystem::temp_directory_path() / "sorx_m2_commit_log_test.wal";
    std::error_code ec;
    std::filesystem::remove(wal_path, ec);

    HashChainDigest expected_hash{};
    {
        FileCommitLog wal(wal_path, {8U, 2U, 1U, false}, false);
        assert(wal.is_open());
        CommitReceipt r1{};
        CommitReceipt r2{};
        {
            AllocationScope scope;
            assert(wal.try_commit_sync(
                       DurabilityLane::Normal,
                       101U,
                       5U,
                       13U,
                       as_intent("wal-order-1"),
                       r1) == CommitStatus::Committed);
            assert(wal.try_commit_sync(
                       DurabilityLane::Cancel,
                       102U,
                       5U,
                       13U,
                       as_intent("wal-cancel-2"),
                       r2) == CommitStatus::Committed);
            assert(scope.count() == 0U);
        }
        assert(wal.durable_high_water() == 2U);
        expected_hash = r2.chain_hash;
    }

    // Append 7 bytes of torn trailing garbage to simulate power loss mid-write.
    {
        std::ofstream raw(wal_path, std::ios::binary | std::ios::app);
        assert(raw.is_open());
        const char torn[] = "SRWL\x00\x01\x99";
        raw.write(torn, sizeof(torn) - 1U);
        assert(raw.good());
    }

    {
        FileCommitLog reopened(wal_path, {8U, 2U, 1U, false}, false);
        assert(reopened.is_open());
        assert(reopened.durable_high_water() == 2U);
        assert(reopened.metadata().latest_chain_hash == expected_hash);

        std::array<std::byte, 64U> buf{};
        std::size_t sz{};
        CommitReceipt r2{};
        assert(reopened.read_intent(2U, buf, sz, r2) == ReadStatus::Ok);
        assert(r2.lane == DurabilityLane::Cancel);
        assert(r2.producer_sequence == 102U);

        const CommitSeq third = reopened.commit_sync(
            as_intent("wal-order-3"), DurabilityLane::Normal, 103U, 5U, 13U);
        assert(third == 3U);
    }

    std::filesystem::remove(wal_path, ec);
}

}  // namespace

int main() {
    test_crc_and_hot_path_128_byte_intent_budget();
    test_in_memory_commit_log_reserved_lanes_and_zero_alloc();
    test_ring_fram_commit_log_power_cut_recovery_and_torn_slot();
    test_file_commit_log_wal_reopen_and_torn_tail();
    return 0;
}
