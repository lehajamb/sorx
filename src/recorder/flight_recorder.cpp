#include "sorx/recorder/flight_recorder.hpp"

#include "sorx/support/crc32c.hpp"
#include "sorx/support/endian_io.hpp"
#include "sorx/support/sha256.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <sys/types.h>
#include <unistd.h>
#endif

namespace sorx::recorder {
namespace {

constexpr std::size_t kRecordHeaderBytes = 8U;
constexpr std::uint8_t kFramSlotMagic = 0xA5U;
constexpr std::uint32_t kWalFileMagic = 0x5352574CU;  // "SRWL"
constexpr std::uint16_t kWalFileVersion = 1U;
constexpr std::size_t kWalHeaderBytes = 48U;

[[nodiscard]] constexpr bool valid_lane(const DurabilityLane lane) noexcept {
    return lane == DurabilityLane::Normal || lane == DurabilityLane::Cancel ||
           lane == DurabilityLane::Reconciliation;
}

using support::get_be16;
using support::get_be32;
using support::get_be64;
using support::put_be16;
using support::put_be32;
using support::put_be64;

template <typename Accumulator>
void update_u32(Accumulator& accumulator, const std::uint32_t value) noexcept {
    std::array<std::byte, 4U> bytes{};
    put_be32(bytes.data(), value);
    accumulator.update(bytes);
}

template <typename Accumulator>
void update_u64(Accumulator& accumulator, const std::uint64_t value) noexcept {
    std::array<std::byte, 8U> bytes{};
    put_be64(bytes.data(), value);
    accumulator.update(bytes);
}

template <typename Accumulator>
void update_lane(Accumulator& accumulator, const DurabilityLane lane) noexcept {
    const std::array<std::byte, 1U> bytes{
        static_cast<std::byte>(static_cast<std::uint8_t>(lane))};
    accumulator.update(bytes);
}

struct LaneAccounting final {
    std::size_t capacity{};
    std::size_t cancel_reserved{};
    std::size_t reconciliation_reserved{};
    std::size_t active_normal{};
    std::size_t active_cancel{};
    std::size_t active_reconciliation{};

    [[nodiscard]] bool valid() const noexcept {
        return capacity != 0U &&
               cancel_reserved <= capacity &&
               reconciliation_reserved <= capacity - cancel_reserved &&
               normal_capacity() != 0U;
    }

    [[nodiscard]] std::size_t normal_capacity() const noexcept {
        return capacity - cancel_reserved - reconciliation_reserved;
    }

    [[nodiscard]] std::size_t active_total() const noexcept {
        return active_normal + active_cancel + active_reconciliation;
    }

    [[nodiscard]] CommitStatus check_admit(const DurabilityLane lane) const noexcept {
        if (active_total() >= capacity) {
            return CommitStatus::CapacityExhausted;
        }
        const std::size_t free_slots = capacity - active_total();
        const std::size_t unmet_cancel =
            active_cancel < cancel_reserved ? (cancel_reserved - active_cancel) : 0U;
        const std::size_t unmet_reconcile =
            active_reconciliation < reconciliation_reserved
                ? (reconciliation_reserved - active_reconciliation)
                : 0U;
        switch (lane) {
            case DurabilityLane::Normal:
                if (active_normal >= normal_capacity() ||
                    free_slots <= unmet_cancel + unmet_reconcile) {
                    return CommitStatus::CapacityReserved;
                }
                return CommitStatus::Committed;
            case DurabilityLane::Cancel:
                if (free_slots <= unmet_reconcile) {
                    return CommitStatus::CapacityReserved;
                }
                return CommitStatus::Committed;
            case DurabilityLane::Reconciliation:
                if (free_slots <= unmet_cancel && active_reconciliation >= reconciliation_reserved) {
                    return CommitStatus::CapacityReserved;
                }
                return CommitStatus::Committed;
        }
        return CommitStatus::InvalidIntent;
    }

    void on_admit(const DurabilityLane lane) noexcept {
        switch (lane) {
            case DurabilityLane::Normal:
                ++active_normal;
                break;
            case DurabilityLane::Cancel:
                ++active_cancel;
                break;
            case DurabilityLane::Reconciliation:
                ++active_reconciliation;
                break;
        }
    }

    void on_release(const DurabilityLane lane) noexcept {
        switch (lane) {
            case DurabilityLane::Normal:
                if (active_normal != 0U) {
                    --active_normal;
                }
                break;
            case DurabilityLane::Cancel:
                if (active_cancel != 0U) {
                    --active_cancel;
                }
                break;
            case DurabilityLane::Reconciliation:
                if (active_reconciliation != 0U) {
                    --active_reconciliation;
                }
                break;
        }
    }
};

[[nodiscard]] CommitReceipt build_receipt(
    const CommitSeq seq,
    const DurabilityLane lane,
    const std::uint64_t producer_sequence,
    const std::uint64_t leadership_epoch,
    const std::uint64_t configuration_generation,
    const std::span<const std::byte> intent_bytes,
    const HashChainDigest& previous_hash) noexcept {
    CommitReceipt receipt{};
    receipt.commit_seq = seq;
    receipt.producer_sequence = producer_sequence;
    receipt.leadership_epoch = leadership_epoch;
    receipt.configuration_generation = configuration_generation;
    receipt.payload_crc32c = crc32c(intent_bytes);
    receipt.payload_size = static_cast<std::uint16_t>(intent_bytes.size());
    receipt.lane = lane;
    receipt.previous_hash = previous_hash;
    receipt.record_hash = compute_commit_record_hash(
        seq,
        lane,
        producer_sequence,
        leadership_epoch,
        configuration_generation,
        receipt.payload_crc32c,
        intent_bytes);
    receipt.chain_hash = compute_commit_chain_hash(
        receipt.previous_hash, receipt.record_hash);
    return receipt;
}

}  // namespace

std::uint32_t crc32c(const std::span<const std::byte> bytes) noexcept {
    support::Crc32c crc;
    crc.update(bytes);
    return crc.finish();
}

HashChainDigest compute_commit_record_hash(
    const CommitSeq commit_seq,
    const DurabilityLane lane,
    const std::uint64_t producer_sequence,
    const std::uint64_t leadership_epoch,
    const std::uint64_t configuration_generation,
    const std::uint32_t payload_crc32c,
    const std::span<const std::byte> intent_bytes) noexcept {
    support::Sha256 sha;
    update_u64(sha, commit_seq);
    update_lane(sha, lane);
    update_u64(sha, producer_sequence);
    update_u64(sha, leadership_epoch);
    update_u64(sha, configuration_generation);
    update_u32(sha, static_cast<std::uint32_t>(intent_bytes.size()));
    update_u32(sha, payload_crc32c);
    sha.update(intent_bytes);
    return sha.finish();
}

HashChainDigest compute_commit_chain_hash(
    const HashChainDigest& previous_hash,
    const HashChainDigest& record_hash) noexcept {
    support::Sha256 sha;
    sha.update(previous_hash);
    sha.update(record_hash);
    return sha.finish();
}

bool verify_commit_receipt(
    const CommitReceipt& receipt,
    const std::span<const std::byte> intent_bytes) noexcept {
    if (!receipt || !valid_lane(receipt.lane) || intent_bytes.empty() ||
        intent_bytes.size() != receipt.payload_size) {
        return false;
    }
    const std::uint32_t expected_crc = crc32c(intent_bytes);
    if (receipt.payload_crc32c != expected_crc) {
        return false;
    }
    const HashChainDigest expected_record_hash = compute_commit_record_hash(
        receipt.commit_seq,
        receipt.lane,
        receipt.producer_sequence,
        receipt.leadership_epoch,
        receipt.configuration_generation,
        expected_crc,
        intent_bytes);
    return receipt.record_hash == expected_record_hash &&
           receipt.chain_hash ==
               compute_commit_chain_hash(receipt.previous_hash, expected_record_hash);
}

bool DispatchAuthorization::valid() const noexcept {
    if (first_child_id == 0U || first_attempt_id == 0U || dispatch_count == 0U) {
        return false;
    }
    const std::uint64_t max_offset = dispatch_count - 1U;
    return max_offset <= std::numeric_limits<std::uint64_t>::max() - first_child_id &&
           max_offset <= std::numeric_limits<std::uint64_t>::max() - first_attempt_id;
}

bool DispatchAuthorization::authorizes(
    const std::uint64_t candidate_child_id,
    const std::uint64_t candidate_attempt_id) const noexcept {
    if (!valid() || candidate_child_id < first_child_id ||
        candidate_attempt_id < first_attempt_id) {
        return false;
    }
    const std::uint64_t child_offset = candidate_child_id - first_child_id;
    const std::uint64_t attempt_offset = candidate_attempt_id - first_attempt_id;
    return child_offset == attempt_offset && child_offset < dispatch_count;
}

DurableBatch::DurableBatch(
    const DurabilityLane lane,
    const std::uint64_t producer_sequence) noexcept
    : lane_(lane), producer_sequence_(producer_sequence) {}

bool DurableBatch::try_append_record(
    const std::uint16_t type,
    const std::uint16_t version,
    const std::span<const std::byte> payload) noexcept {
    if (type == 0U || version == 0U ||
        record_count_ >= kMaximumDurableRecordsPerBatch ||
        payload.size() > encoded_.size() - encoded_size_ ||
        kRecordHeaderBytes > encoded_.size() - encoded_size_ - payload.size()) {
        return false;
    }
    record_offsets_[record_count_] = encoded_size_;
    std::byte* const cursor = encoded_.data() + encoded_size_;
    put_be16(cursor, type);
    put_be16(cursor + 2U, version);
    put_be32(cursor + 4U, static_cast<std::uint32_t>(payload.size()));
    if (!payload.empty()) {
        std::memcpy(cursor + kRecordHeaderBytes, payload.data(), payload.size());
    }
    encoded_size_ += static_cast<std::uint32_t>(kRecordHeaderBytes + payload.size());
    ++record_count_;
    return true;
}

void DurableBatch::clear() noexcept {
    record_count_ = 0U;
    encoded_size_ = 0U;
    dispatch_authorization_ = {};
}

DurabilityLane DurableBatch::lane() const noexcept { return lane_; }
std::uint64_t DurableBatch::producer_sequence() const noexcept { return producer_sequence_; }
void DurableBatch::set_producer_sequence(const std::uint64_t value) noexcept {
    producer_sequence_ = value;
}
std::uint64_t DurableBatch::leadership_epoch() const noexcept { return leadership_epoch_; }
void DurableBatch::set_leadership_epoch(const std::uint64_t value) noexcept {
    leadership_epoch_ = value;
}
std::uint64_t DurableBatch::configuration_generation() const noexcept {
    return configuration_generation_;
}
void DurableBatch::set_configuration_generation(const std::uint64_t value) noexcept {
    configuration_generation_ = value;
}
DispatchAuthorization DurableBatch::dispatch_authorization() const noexcept {
    return dispatch_authorization_;
}
bool DurableBatch::set_dispatch_authorization(
    const DispatchAuthorization authorization) noexcept {
    if (!authorization.valid()) {
        return false;
    }
    dispatch_authorization_ = authorization;
    return true;
}
std::size_t DurableBatch::record_count() const noexcept { return record_count_; }
std::size_t DurableBatch::encoded_size() const noexcept { return encoded_size_; }
std::span<const std::byte> DurableBatch::encoded_bytes() const noexcept {
    return {encoded_.data(), encoded_size_};
}

std::optional<DurableRecordView> DurableBatch::record(
    const std::size_t index) const noexcept {
    if (index >= record_count_) {
        return std::nullopt;
    }
    const std::uint32_t offset = record_offsets_[index];
    if (offset + kRecordHeaderBytes > encoded_size_) {
        return std::nullopt;
    }
    const std::byte* const cursor = encoded_.data() + offset;
    const std::uint16_t type = get_be16(cursor);
    const std::uint16_t version = get_be16(cursor + 2U);
    const std::uint32_t length = get_be32(cursor + 4U);
    if (length > encoded_size_ - offset - kRecordHeaderBytes) {
        return std::nullopt;
    }
    return DurableRecordView{
        type, version, {cursor + kRecordHeaderBytes, length}};
}

std::uint32_t DurableBatch::payload_crc32c() const noexcept {
    return crc32c(encoded_bytes());
}

bool DurableBatch::valid() const noexcept {
    if (!valid_lane(lane_) || producer_sequence_ == 0U ||
        leadership_epoch_ == 0U || configuration_generation_ == 0U ||
        !dispatch_authorization_.valid() || record_count_ == 0U ||
        record_count_ > kMaximumDurableRecordsPerBatch ||
        encoded_size_ == 0U || encoded_size_ > encoded_.size()) {
        return false;
    }
    std::size_t cursor = 0U;
    for (std::size_t index = 0U; index < record_count_; ++index) {
        if (record_offsets_[index] != cursor ||
            cursor + kRecordHeaderBytes > encoded_size_) {
            return false;
        }
        const std::uint16_t type = get_be16(encoded_.data() + cursor);
        const std::uint16_t version = get_be16(encoded_.data() + cursor + 2U);
        const std::uint32_t size = get_be32(encoded_.data() + cursor + 4U);
        if (type == 0U || version == 0U ||
            size > encoded_size_ - cursor - kRecordHeaderBytes) {
            return false;
        }
        cursor += kRecordHeaderBytes + size;
    }
    return cursor == encoded_size_;
}

bool DurableBatch::assign_encoded(
    const DurabilityLane lane,
    const std::uint64_t producer_sequence,
    const std::uint64_t leadership_epoch,
    const std::uint64_t configuration_generation,
    const DispatchAuthorization dispatch_authorization,
    const std::uint16_t record_count,
    const std::span<const std::byte> bytes) noexcept {
    if (bytes.size() > encoded_.size() ||
        record_count > kMaximumDurableRecordsPerBatch) {
        return false;
    }
    lane_ = lane;
    producer_sequence_ = producer_sequence;
    leadership_epoch_ = leadership_epoch;
    configuration_generation_ = configuration_generation;
    dispatch_authorization_ = dispatch_authorization;
    record_count_ = record_count;
    encoded_size_ = static_cast<std::uint32_t>(bytes.size());
    record_offsets_.fill(0U);
    if (!bytes.empty()) {
        std::memcpy(encoded_.data(), bytes.data(), bytes.size());
    }
    std::size_t cursor = 0U;
    for (std::uint16_t index = 0U; index < record_count; ++index) {
        if (cursor + kRecordHeaderBytes > encoded_size_) {
            return false;
        }
        record_offsets_[index] = static_cast<std::uint32_t>(cursor);
        const std::uint32_t length = get_be32(encoded_.data() + cursor + 4U);
        if (length > encoded_size_ - cursor - kRecordHeaderBytes) {
            return false;
        }
        cursor += kRecordHeaderBytes + length;
    }
    return cursor == encoded_size_ && valid();
}

// ---------------------------------------------------------------------------
// InMemoryCommitLog
// ---------------------------------------------------------------------------

struct InMemoryCommitLog::Impl final {
    struct Slot final {
        bool occupied{};
        bool active{};
        bool has_tca_batch{};
        std::uint32_t tca_batch_crc32c{};
        CommitReceipt receipt{};
        std::array<std::byte, kMaximumCommitIntentBytes> intent{};
        DurableBatch tca_batch{};
    };

    CommitLogConfiguration config{};
    LaneAccounting lanes{};
    std::vector<Slot> slots;
    std::atomic<CommitSeq> high_water{0U};
    CommitSeq acknowledged_through{0U};
    CommitSeq first_retained_seq{0U};
    std::size_t retained_count{0U};
    std::uint64_t overwritten_records{0U};
    std::uint64_t rejected_commits{0U};
    HashChainDigest latest_chain_hash{};
    CommitStatus next_fault{CommitStatus::Committed};

    explicit Impl(const CommitLogConfiguration& supplied)
        : config(supplied),
          lanes{supplied.capacity,
                supplied.cancel_reserved_capacity,
                supplied.reconciliation_reserved_capacity},
          slots(supplied.capacity) {
        if (!lanes.valid()) {
            throw std::invalid_argument("Invalid InMemoryCommitLog capacities");
        }
    }

    [[nodiscard]] Slot* find_slot(const CommitSeq seq) noexcept {
        if (seq == 0U || retained_count == 0U || seq < first_retained_seq ||
            seq > high_water.load(std::memory_order_acquire)) {
            return nullptr;
        }
        Slot& candidate = slots[static_cast<std::size_t>((seq - 1U) % config.capacity)];
        return (candidate.occupied && candidate.receipt.commit_seq == seq)
            ? &candidate
            : nullptr;
    }

    [[nodiscard]] const Slot* find_slot(const CommitSeq seq) const noexcept {
        if (seq == 0U || retained_count == 0U || seq < first_retained_seq ||
            seq > high_water.load(std::memory_order_acquire)) {
            return nullptr;
        }
        const Slot& candidate =
            slots[static_cast<std::size_t>((seq - 1U) % config.capacity)];
        return (candidate.occupied && candidate.receipt.commit_seq == seq)
            ? &candidate
            : nullptr;
    }
};

InMemoryCommitLog::InMemoryCommitLog(const CommitLogConfiguration configuration)
    : impl_(std::make_unique<Impl>(configuration)) {}

InMemoryCommitLog::~InMemoryCommitLog() = default;
InMemoryCommitLog::InMemoryCommitLog(InMemoryCommitLog&&) noexcept = default;
InMemoryCommitLog& InMemoryCommitLog::operator=(InMemoryCommitLog&&) noexcept = default;

CommitStatus InMemoryCommitLog::try_commit_sync(
    const DurabilityLane lane,
    const std::uint64_t producer_sequence,
    const std::uint64_t leadership_epoch,
    const std::uint64_t configuration_generation,
    const std::span<const std::byte> intent_bytes,
    CommitReceipt& receipt) noexcept {
    receipt = {};
    if (!impl_) {
        return CommitStatus::BackendFailure;
    }
    if (impl_->next_fault != CommitStatus::Committed) {
        const CommitStatus fault = impl_->next_fault;
        impl_->next_fault = CommitStatus::Committed;
        ++impl_->rejected_commits;
        return fault;
    }
    if (!valid_lane(lane) || producer_sequence == 0U ||
        leadership_epoch == 0U || configuration_generation == 0U ||
        intent_bytes.empty()) {
        ++impl_->rejected_commits;
        return CommitStatus::InvalidIntent;
    }
    if (intent_bytes.size() > kMaximumCommitIntentBytes) {
        ++impl_->rejected_commits;
        return CommitStatus::IntentTooLarge;
    }
    const CommitStatus admitted = impl_->lanes.check_admit(lane);
    if (admitted != CommitStatus::Committed) {
        ++impl_->rejected_commits;
        return admitted;
    }

    const CommitSeq next_seq =
        impl_->high_water.load(std::memory_order_relaxed) + 1U;
    Impl::Slot& target =
        impl_->slots[static_cast<std::size_t>((next_seq - 1U) % impl_->config.capacity)];
    if (target.occupied) {
        if (target.active) {
            ++impl_->rejected_commits;
            return CommitStatus::CapacityExhausted;
        }
        ++impl_->overwritten_records;
        if (impl_->first_retained_seq == target.receipt.commit_seq) {
            ++impl_->first_retained_seq;
        }
    } else {
        ++impl_->retained_count;
        if (impl_->first_retained_seq == 0U) {
            impl_->first_retained_seq = next_seq;
        }
    }

    const CommitReceipt committed = build_receipt(
        next_seq,
        lane,
        producer_sequence,
        leadership_epoch,
        configuration_generation,
        intent_bytes,
        impl_->latest_chain_hash);
    std::memcpy(target.intent.data(), intent_bytes.data(), intent_bytes.size());
    target.receipt = committed;
    target.occupied = true;
    target.active = true;
    target.has_tca_batch = false;
    target.tca_batch_crc32c = 0U;
    target.tca_batch.clear();

    impl_->lanes.on_admit(lane);
    impl_->latest_chain_hash = committed.chain_hash;
    impl_->high_water.store(next_seq, std::memory_order_release);
    receipt = committed;
    return CommitStatus::Committed;
}

CommitSeq InMemoryCommitLog::durable_high_water() const noexcept {
    return impl_ ? impl_->high_water.load(std::memory_order_acquire) : 0U;
}

ReadStatus InMemoryCommitLog::read_intent(
    const CommitSeq seq,
    const std::span<std::byte> destination,
    std::size_t& actual_size,
    CommitReceipt& receipt) const noexcept {
    actual_size = 0U;
    receipt = {};
    if (!impl_ || seq == 0U || seq > durable_high_water()) {
        return ReadStatus::InvalidCommitSeq;
    }
    const Impl::Slot* const slot = impl_->find_slot(seq);
    if (slot == nullptr) {
        return ReadStatus::NotRetained;
    }
    const std::span<const std::byte> stored{
        slot->intent.data(), slot->receipt.payload_size};
    if (!verify_commit_receipt(slot->receipt, stored)) {
        return ReadStatus::Corrupt;
    }
    actual_size = stored.size();
    if (destination.size() < stored.size()) {
        return ReadStatus::BufferTooSmall;
    }
    std::memcpy(destination.data(), stored.data(), stored.size());
    receipt = slot->receipt;
    return ReadStatus::Ok;
}

ReplayStatus InMemoryCommitLog::replay(
    const ReplayRange range,
    ICommitReplaySink& sink) const noexcept {
    if (!impl_) {
        return ReplayStatus::InvalidRange;
    }
    const CommitSeq newest = durable_high_water();
    if (newest == 0U) {
        return ReplayStatus::Empty;
    }
    if (range.first_commit_seq == 0U ||
        range.last_commit_seq < range.first_commit_seq) {
        return ReplayStatus::InvalidRange;
    }
    if (range.first_commit_seq < impl_->first_retained_seq ||
        range.last_commit_seq > newest) {
        return ReplayStatus::NotRetained;
    }
    for (CommitSeq seq = range.first_commit_seq; seq <= range.last_commit_seq; ++seq) {
        const Impl::Slot* const slot = impl_->find_slot(seq);
        if (slot == nullptr) {
            return ReplayStatus::NotRetained;
        }
        const std::span<const std::byte> stored{
            slot->intent.data(), slot->receipt.payload_size};
        if (!verify_commit_receipt(slot->receipt, stored)) {
            return ReplayStatus::Corrupt;
        }
        if (!sink.on_commit(slot->receipt, stored)) {
            return ReplayStatus::SinkStopped;
        }
    }
    return ReplayStatus::Ok;
}

AcknowledgeStatus InMemoryCommitLog::acknowledge(
    const CommitSeq through_seq) noexcept {
    if (!impl_ || through_seq == 0U || through_seq > durable_high_water()) {
        return AcknowledgeStatus::InvalidCommitSeq;
    }
    if (through_seq <= impl_->acknowledged_through) {
        return AcknowledgeStatus::Unchanged;
    }
    const CommitSeq start =
        std::max(impl_->acknowledged_through + 1U, impl_->first_retained_seq);
    for (CommitSeq seq = start; seq <= through_seq; ++seq) {
        if (Impl::Slot* const slot = impl_->find_slot(seq);
            slot != nullptr && slot->active) {
            slot->active = false;
            impl_->lanes.on_release(slot->receipt.lane);
        }
    }
    impl_->acknowledged_through = through_seq;
    return AcknowledgeStatus::Advanced;
}

bool InMemoryCommitLog::captures_tca_batches() const noexcept {
    return impl_ && impl_->config.capture_tca_batches;
}

void InMemoryCommitLog::export_tca_batch(
    const CommitReceipt& receipt,
    const DurableBatch& batch) noexcept {
    if (!impl_ || !impl_->config.capture_tca_batches || !batch.valid()) {
        return;
    }
    if (Impl::Slot* const slot = impl_->find_slot(receipt.commit_seq);
        slot != nullptr && slot->receipt == receipt) {
        slot->tca_batch = batch;
        slot->tca_batch_crc32c = batch.payload_crc32c();
        slot->has_tca_batch = true;
    }
}

ReadStatus InMemoryCommitLog::read_tca_batch(
    const CommitSeq seq,
    DurableBatch& batch,
    CommitReceipt& receipt) const noexcept {
    batch.clear();
    receipt = {};
    if (!impl_ || seq == 0U || seq > durable_high_water()) {
        return ReadStatus::InvalidCommitSeq;
    }
    const Impl::Slot* const slot = impl_->find_slot(seq);
    if (slot == nullptr || !slot->has_tca_batch) {
        return ReadStatus::NotRetained;
    }
    const std::span<const std::byte> stored{
        slot->intent.data(), slot->receipt.payload_size};
    if (!verify_commit_receipt(slot->receipt, stored) ||
        !slot->tca_batch.valid() ||
        slot->tca_batch.payload_crc32c() != slot->tca_batch_crc32c) {
        return ReadStatus::Corrupt;
    }
    batch = slot->tca_batch;
    receipt = slot->receipt;
    return ReadStatus::Ok;
}

CommitLogMetadata InMemoryCommitLog::metadata() const noexcept {
    CommitLogMetadata out{};
    if (!impl_) {
        return out;
    }
    const CommitSeq newest = durable_high_water();
    out.capacity = impl_->config.capacity;
    out.normal_capacity = impl_->lanes.normal_capacity();
    out.cancel_reserved_capacity = impl_->config.cancel_reserved_capacity;
    out.reconciliation_reserved_capacity =
        impl_->config.reconciliation_reserved_capacity;
    out.retained_records = impl_->retained_count;
    out.protected_normal_records = impl_->lanes.active_normal;
    out.protected_cancel_records = impl_->lanes.active_cancel;
    out.protected_reconciliation_records = impl_->lanes.active_reconciliation;
    out.durable_high_water = newest;
    out.acknowledged_through = impl_->acknowledged_through;
    out.overwritten_records = impl_->overwritten_records;
    out.rejected_commits = impl_->rejected_commits;
    out.retained = RetainedRange{
        impl_->retained_count == 0U,
        impl_->retained_count == 0U ? 0U : impl_->first_retained_seq,
        newest};
    out.latest_chain_hash = impl_->latest_chain_hash;
    return out;
}

void InMemoryCommitLog::set_next_commit_fault_for_testing(
    const CommitStatus fault) noexcept {
    if (impl_) {
        impl_->next_fault = fault;
    }
}

bool InMemoryCommitLog::corrupt_intent_for_testing(
    const CommitSeq seq,
    const std::size_t byte_offset) noexcept {
    if (!impl_) {
        return false;
    }
    Impl::Slot* const slot = impl_->find_slot(seq);
    if (slot == nullptr || byte_offset >= slot->receipt.payload_size) {
        return false;
    }
    slot->intent[byte_offset] ^= std::byte{0x01U};
    return true;
}

bool InMemoryCommitLog::corrupt_tca_batch_for_testing(
    const CommitSeq seq,
    const std::size_t byte_offset) noexcept {
    if (!impl_) {
        return false;
    }
    Impl::Slot* const slot = impl_->find_slot(seq);
    if (slot == nullptr || !slot->has_tca_batch ||
        byte_offset >= slot->tca_batch.encoded_size()) {
        return false;
    }
    slot->tca_batch.encoded_[byte_offset] ^= std::byte{0x01U};
    return true;
}

// ---------------------------------------------------------------------------
// RingFramCommitLog (176-byte fixed-slot circular FRAM layout)
// Layout:
//   [0..8)     begin_seq (u64 BE)
//   [8..16)    producer_sequence (u64 BE)
//   [16..24)   leadership_epoch (u64 BE)
//   [24..32)   configuration_generation (u64 BE)
//   [32..36)   payload_crc32c (u32 BE)
//   [36..38)   payload_size (u16 BE, 1..128)
//   [38]       lane (u8)
//   [39]       magic (0xA5)
//   [40..168)  payload[128]
//   [168..176) commit_seq (u64 BE, written last)
// ---------------------------------------------------------------------------

struct RingFramCommitLog::Impl final {
    struct SlotMeta final {
        bool active{};
        DurabilityLane lane{DurabilityLane::Normal};
        CommitSeq seq{};
        HashChainDigest previous_hash{};
        HashChainDigest record_hash{};
        HashChainDigest chain_hash{};
    };

    std::vector<std::byte> owned_storage;
    std::span<std::byte> storage{};
    std::size_t slot_count{};
    LaneAccounting lanes{};
    std::vector<SlotMeta> meta;
    std::atomic<CommitSeq> high_water{0U};
    CommitSeq acknowledged_through{0U};
    CommitSeq first_retained_seq{0U};
    std::size_t retained_count{0U};
    std::uint64_t overwritten_records{0U};
    std::uint64_t rejected_commits{0U};
    HashChainDigest latest_chain_hash{};

    Impl(
        const std::span<std::byte> external_bytes,
        const std::size_t owned_slots,
        const std::size_t cancel_reserved,
        const std::size_t reconciliation_reserved,
        const bool recover_existing) {
        if (external_bytes.empty()) {
            if (owned_slots == 0U) {
                throw std::invalid_argument("RingFramCommitLog requires non-zero capacity");
            }
            owned_storage.resize(owned_slots * kRingFramSlotBytes, std::byte{0});
            storage = owned_storage;
            slot_count = owned_slots;
        } else {
            if (external_bytes.size() < kRingFramSlotBytes ||
                (external_bytes.size() % kRingFramSlotBytes) != 0U) {
                throw std::invalid_argument(
                    "RingFramCommitLog external storage must be a multiple of kRingFramSlotBytes");
            }
            storage = external_bytes;
            slot_count = external_bytes.size() / kRingFramSlotBytes;
            if (!recover_existing) {
                std::fill(storage.begin(), storage.end(), std::byte{0});
            }
        }
        lanes = LaneAccounting{slot_count, cancel_reserved, reconciliation_reserved};
        if (!lanes.valid()) {
            throw std::invalid_argument("Invalid RingFramCommitLog lane reservations");
        }
        meta.resize(slot_count);
        if (recover_existing) {
            recover_slots();
        }
    }

    [[nodiscard]] std::byte* slot_ptr(const CommitSeq seq) noexcept {
        return storage.data() +
               static_cast<std::size_t>((seq - 1U) % slot_count) * kRingFramSlotBytes;
    }

    [[nodiscard]] const std::byte* slot_ptr(const CommitSeq seq) const noexcept {
        return storage.data() +
               static_cast<std::size_t>((seq - 1U) % slot_count) * kRingFramSlotBytes;
    }

    [[nodiscard]] static bool parse_valid_slot(
        const std::byte* const base,
        CommitSeq& out_seq,
        DurabilityLane& out_lane,
        std::uint64_t& out_producer_seq,
        std::uint64_t& out_epoch,
        std::uint64_t& out_gen,
        std::uint32_t& out_crc,
        std::uint16_t& out_size) noexcept {
        const CommitSeq begin_seq = get_be64(base);
        const CommitSeq commit_seq = get_be64(base + 168U);
        const std::uint8_t lane_raw = std::to_integer<std::uint8_t>(base[38U]);
        const std::uint8_t magic = std::to_integer<std::uint8_t>(base[39U]);
        const std::uint16_t size = get_be16(base + 36U);
        if (begin_seq == 0U || begin_seq != commit_seq || magic != kFramSlotMagic ||
            size == 0U || size > kRingFramSlotPayloadBytes || lane_raw > 2U) {
            return false;
        }
        const auto lane = static_cast<DurabilityLane>(lane_raw);
        if (!valid_lane(lane)) {
            return false;
        }
        const std::uint64_t producer_seq = get_be64(base + 8U);
        const std::uint64_t epoch = get_be64(base + 16U);
        const std::uint64_t gen = get_be64(base + 24U);
        const std::uint32_t stored_crc = get_be32(base + 32U);
        if (producer_seq == 0U || epoch == 0U || gen == 0U) {
            return false;
        }
        const std::span<const std::byte> payload{base + 40U, size};
        if (crc32c(payload) != stored_crc) {
            return false;
        }
        out_seq = commit_seq;
        out_lane = lane;
        out_producer_seq = producer_seq;
        out_epoch = epoch;
        out_gen = gen;
        out_crc = stored_crc;
        out_size = size;
        return true;
    }

    void recover_slots() noexcept {
        struct FoundSlot final {
            std::size_t index{};
            CommitSeq seq{};
            DurabilityLane lane{};
            std::uint64_t producer_seq{};
            std::uint64_t epoch{};
            std::uint64_t gen{};
            std::uint32_t crc{};
            std::uint16_t size{};
        };
        std::vector<FoundSlot> found;
        found.reserve(slot_count);
        for (std::size_t idx = 0U; idx < slot_count; ++idx) {
            const std::byte* const base = storage.data() + idx * kRingFramSlotBytes;
            FoundSlot item{idx};
            if (parse_valid_slot(
                    base,
                    item.seq,
                    item.lane,
                    item.producer_seq,
                    item.epoch,
                    item.gen,
                    item.crc,
                    item.size) &&
                ((item.seq - 1U) % slot_count) == idx) {
                found.push_back(item);
            }
        }
        if (found.empty()) {
            return;
        }
        std::sort(
            found.begin(),
            found.end(),
            [](const FoundSlot& lhs, const FoundSlot& rhs) noexcept {
                return lhs.seq < rhs.seq;
            });
        // Keep only the contiguous trailing run ending at the newest valid slot.
        std::size_t run_start = found.size() - 1U;
        while (run_start > 0U &&
               found[run_start - 1U].seq + 1U == found[run_start].seq) {
            --run_start;
        }
        HashChainDigest running_hash{};
        for (std::size_t pos = run_start; pos < found.size(); ++pos) {
            const FoundSlot& item = found[pos];
            const std::byte* const base =
                storage.data() + item.index * kRingFramSlotBytes;
            const std::span<const std::byte> payload{base + 40U, item.size};
            const HashChainDigest rec_hash = compute_commit_record_hash(
                item.seq,
                item.lane,
                item.producer_seq,
                item.epoch,
                item.gen,
                item.crc,
                payload);
            const HashChainDigest next_chain =
                compute_commit_chain_hash(running_hash, rec_hash);
            meta[item.index] = SlotMeta{
                true, item.lane, item.seq, running_hash, rec_hash, next_chain};
            lanes.on_admit(item.lane);
            running_hash = next_chain;
        }
        first_retained_seq = found[run_start].seq;
        retained_count = found.size() - run_start;
        latest_chain_hash = running_hash;
        high_water.store(found.back().seq, std::memory_order_release);
    }
};

RingFramCommitLog::RingFramCommitLog(const CommitLogConfiguration configuration)
    : impl_(std::make_unique<Impl>(
          std::span<std::byte>{},
          configuration.capacity,
          configuration.cancel_reserved_capacity,
          configuration.reconciliation_reserved_capacity,
          false)) {}

RingFramCommitLog::RingFramCommitLog(
    const std::span<std::byte> external_storage,
    const std::size_t cancel_reserved_capacity,
    const std::size_t reconciliation_reserved_capacity,
    const bool recover_existing)
    : impl_(std::make_unique<Impl>(
          external_storage,
          0U,
          cancel_reserved_capacity,
          reconciliation_reserved_capacity,
          recover_existing)) {}

RingFramCommitLog::~RingFramCommitLog() = default;
RingFramCommitLog::RingFramCommitLog(RingFramCommitLog&&) noexcept = default;
RingFramCommitLog& RingFramCommitLog::operator=(RingFramCommitLog&&) noexcept = default;

CommitStatus RingFramCommitLog::try_commit_sync(
    const DurabilityLane lane,
    const std::uint64_t producer_sequence,
    const std::uint64_t leadership_epoch,
    const std::uint64_t configuration_generation,
    const std::span<const std::byte> intent_bytes,
    CommitReceipt& receipt) noexcept {
    receipt = {};
    if (!impl_) {
        return CommitStatus::BackendFailure;
    }
    if (!valid_lane(lane) || producer_sequence == 0U ||
        leadership_epoch == 0U || configuration_generation == 0U ||
        intent_bytes.empty()) {
        ++impl_->rejected_commits;
        return CommitStatus::InvalidIntent;
    }
    if (intent_bytes.size() > kRingFramSlotPayloadBytes) {
        ++impl_->rejected_commits;
        return CommitStatus::IntentTooLarge;
    }
    const CommitStatus admitted = impl_->lanes.check_admit(lane);
    if (admitted != CommitStatus::Committed) {
        ++impl_->rejected_commits;
        return admitted;
    }

    const CommitSeq next_seq =
        impl_->high_water.load(std::memory_order_relaxed) + 1U;
    const std::size_t slot_index =
        static_cast<std::size_t>((next_seq - 1U) % impl_->slot_count);
    Impl::SlotMeta& slot_meta = impl_->meta[slot_index];
    if (slot_meta.seq != 0U) {
        if (slot_meta.active) {
            ++impl_->rejected_commits;
            return CommitStatus::CapacityExhausted;
        }
        ++impl_->overwritten_records;
        if (impl_->first_retained_seq == slot_meta.seq) {
            ++impl_->first_retained_seq;
        }
    } else {
        ++impl_->retained_count;
        if (impl_->first_retained_seq == 0U) {
            impl_->first_retained_seq = next_seq;
        }
    }

    const CommitReceipt committed = build_receipt(
        next_seq,
        lane,
        producer_sequence,
        leadership_epoch,
        configuration_generation,
        intent_bytes,
        impl_->latest_chain_hash);

    std::byte* const base = impl_->slot_ptr(next_seq);
    // Zero commit_seq footer before staging header + payload to guard against torn writes.
    put_be64(base + 168U, 0U);
    put_be64(base, next_seq);
    put_be64(base + 8U, producer_sequence);
    put_be64(base + 16U, leadership_epoch);
    put_be64(base + 24U, configuration_generation);
    put_be32(base + 32U, committed.payload_crc32c);
    put_be16(base + 36U, committed.payload_size);
    base[38U] = static_cast<std::byte>(static_cast<std::uint8_t>(lane));
    base[39U] = static_cast<std::byte>(kFramSlotMagic);
    std::memcpy(base + 40U, intent_bytes.data(), intent_bytes.size());
    if (intent_bytes.size() < kRingFramSlotPayloadBytes) {
        std::memset(
            base + 40U + intent_bytes.size(),
            0,
            kRingFramSlotPayloadBytes - intent_bytes.size());
    }
    std::atomic_thread_fence(std::memory_order_release);
    put_be64(base + 168U, next_seq);

    slot_meta = Impl::SlotMeta{
        true,
        lane,
        next_seq,
        committed.previous_hash,
        committed.record_hash,
        committed.chain_hash};
    impl_->lanes.on_admit(lane);
    impl_->latest_chain_hash = committed.chain_hash;
    impl_->high_water.store(next_seq, std::memory_order_release);
    receipt = committed;
    return CommitStatus::Committed;
}

CommitSeq RingFramCommitLog::durable_high_water() const noexcept {
    return impl_ ? impl_->high_water.load(std::memory_order_acquire) : 0U;
}

ReadStatus RingFramCommitLog::read_intent(
    const CommitSeq seq,
    const std::span<std::byte> destination,
    std::size_t& actual_size,
    CommitReceipt& receipt) const noexcept {
    actual_size = 0U;
    receipt = {};
    if (!impl_ || seq == 0U || seq > durable_high_water()) {
        return ReadStatus::InvalidCommitSeq;
    }
    if (impl_->retained_count == 0U || seq < impl_->first_retained_seq) {
        return ReadStatus::NotRetained;
    }
    const std::size_t idx = static_cast<std::size_t>((seq - 1U) % impl_->slot_count);
    const Impl::SlotMeta& slot_meta = impl_->meta[idx];
    if (slot_meta.seq != seq) {
        return ReadStatus::NotRetained;
    }
    const std::byte* const base = impl_->slot_ptr(seq);
    CommitSeq parsed_seq{};
    DurabilityLane lane{};
    std::uint64_t producer_seq{};
    std::uint64_t epoch{};
    std::uint64_t gen{};
    std::uint32_t crc{};
    std::uint16_t size{};
    if (!Impl::parse_valid_slot(
            base, parsed_seq, lane, producer_seq, epoch, gen, crc, size) ||
        parsed_seq != seq) {
        return ReadStatus::Corrupt;
    }
    const std::span<const std::byte> payload{base + 40U, size};
    CommitReceipt built{};
    built.commit_seq = seq;
    built.producer_sequence = producer_seq;
    built.leadership_epoch = epoch;
    built.configuration_generation = gen;
    built.payload_crc32c = crc;
    built.payload_size = size;
    built.lane = lane;
    built.previous_hash = slot_meta.previous_hash;
    built.record_hash = slot_meta.record_hash;
    built.chain_hash = slot_meta.chain_hash;
    if (!verify_commit_receipt(built, payload)) {
        return ReadStatus::Corrupt;
    }
    actual_size = size;
    if (destination.size() < size) {
        return ReadStatus::BufferTooSmall;
    }
    std::memcpy(destination.data(), payload.data(), size);
    receipt = built;
    return ReadStatus::Ok;
}

ReplayStatus RingFramCommitLog::replay(
    const ReplayRange range,
    ICommitReplaySink& sink) const noexcept {
    if (!impl_) {
        return ReplayStatus::InvalidRange;
    }
    const CommitSeq newest = durable_high_water();
    if (newest == 0U) {
        return ReplayStatus::Empty;
    }
    if (range.first_commit_seq == 0U ||
        range.last_commit_seq < range.first_commit_seq) {
        return ReplayStatus::InvalidRange;
    }
    if (range.first_commit_seq < impl_->first_retained_seq ||
        range.last_commit_seq > newest) {
        return ReplayStatus::NotRetained;
    }
    std::array<std::byte, kRingFramSlotPayloadBytes> buffer{};
    for (CommitSeq seq = range.first_commit_seq; seq <= range.last_commit_seq; ++seq) {
        std::size_t size{};
        CommitReceipt receipt{};
        const ReadStatus st = read_intent(seq, buffer, size, receipt);
        if (st == ReadStatus::NotRetained) {
            return ReplayStatus::NotRetained;
        }
        if (st != ReadStatus::Ok) {
            return ReplayStatus::Corrupt;
        }
        if (!sink.on_commit(receipt, {buffer.data(), size})) {
            return ReplayStatus::SinkStopped;
        }
    }
    return ReplayStatus::Ok;
}

AcknowledgeStatus RingFramCommitLog::acknowledge(
    const CommitSeq through_seq) noexcept {
    if (!impl_ || through_seq == 0U || through_seq > durable_high_water()) {
        return AcknowledgeStatus::InvalidCommitSeq;
    }
    if (through_seq <= impl_->acknowledged_through) {
        return AcknowledgeStatus::Unchanged;
    }
    const CommitSeq start =
        std::max(impl_->acknowledged_through + 1U, impl_->first_retained_seq);
    for (CommitSeq seq = start; seq <= through_seq; ++seq) {
        const std::size_t idx =
            static_cast<std::size_t>((seq - 1U) % impl_->slot_count);
        Impl::SlotMeta& slot_meta = impl_->meta[idx];
        if (slot_meta.seq == seq && slot_meta.active) {
            slot_meta.active = false;
            impl_->lanes.on_release(slot_meta.lane);
        }
    }
    impl_->acknowledged_through = through_seq;
    return AcknowledgeStatus::Advanced;
}

CommitLogMetadata RingFramCommitLog::metadata() const noexcept {
    CommitLogMetadata out{};
    if (!impl_) {
        return out;
    }
    const CommitSeq newest = durable_high_water();
    out.capacity = impl_->slot_count;
    out.normal_capacity = impl_->lanes.normal_capacity();
    out.cancel_reserved_capacity = impl_->lanes.cancel_reserved;
    out.reconciliation_reserved_capacity = impl_->lanes.reconciliation_reserved;
    out.retained_records = impl_->retained_count;
    out.protected_normal_records = impl_->lanes.active_normal;
    out.protected_cancel_records = impl_->lanes.active_cancel;
    out.protected_reconciliation_records = impl_->lanes.active_reconciliation;
    out.durable_high_water = newest;
    out.acknowledged_through = impl_->acknowledged_through;
    out.overwritten_records = impl_->overwritten_records;
    out.rejected_commits = impl_->rejected_commits;
    out.retained = RetainedRange{
        impl_->retained_count == 0U,
        impl_->retained_count == 0U ? 0U : impl_->first_retained_seq,
        newest};
    out.latest_chain_hash = impl_->latest_chain_hash;
    return out;
}

std::span<const std::byte> RingFramCommitLog::raw_storage() const noexcept {
    return impl_ ? std::span<const std::byte>{impl_->storage}
                 : std::span<const std::byte>{};
}

bool RingFramCommitLog::tear_slot_for_testing(const CommitSeq seq) noexcept {
    if (!impl_ || seq == 0U || seq > durable_high_water() ||
        seq < impl_->first_retained_seq) {
        return false;
    }
    std::byte* const base = impl_->slot_ptr(seq);
    put_be64(base + 168U, 0U);
    return true;
}

bool RingFramCommitLog::corrupt_slot_payload_for_testing(
    const CommitSeq seq,
    const std::size_t byte_offset) noexcept {
    if (!impl_ || seq == 0U || seq > durable_high_water() ||
        seq < impl_->first_retained_seq ||
        byte_offset >= kRingFramSlotPayloadBytes) {
        return false;
    }
    std::byte* const base = impl_->slot_ptr(seq);
    base[40U + byte_offset] ^= std::byte{0x01U};
    return true;
}

// ---------------------------------------------------------------------------
// FileCommitLog (append-only WAL with 48-byte framed records + CRC32C)
// Header layout (48 B):
//   [0..4)   magic "SRWL" (u32 BE)
//   [4..6)   version = 1 (u16 BE)
//   [6]      lane (u8)
//   [7]      reserved = 0 (u8)
//   [8..16)  commit_seq (u64 BE)
//   [16..24) producer_sequence (u64 BE)
//   [24..32) leadership_epoch (u64 BE)
//   [32..40) configuration_generation (u64 BE)
//   [40..42) payload_size (u16 BE)
//   [42..44) reserved = 0 (u16 BE)
//   [44..48) frame_crc32c (u32 BE over [0..44) + payload)
// ---------------------------------------------------------------------------

struct FileCommitLog::Impl final {
    struct CachedEntry final {
        bool occupied{};
        bool active{};
        CommitReceipt receipt{};
        std::array<std::byte, kMaximumCommitIntentBytes> intent{};
    };

    CommitLogConfiguration config{};
    LaneAccounting lanes{};
    bool sync_on_commit{true};
    std::FILE* file{nullptr};
    std::vector<CachedEntry> ring;
    std::atomic<CommitSeq> high_water{0U};
    CommitSeq acknowledged_through{0U};
    CommitSeq first_retained_seq{0U};
    std::size_t retained_count{0U};
    std::uint64_t overwritten_records{0U};
    std::uint64_t rejected_commits{0U};
    HashChainDigest latest_chain_hash{};

    Impl(
        const std::filesystem::path& path,
        const CommitLogConfiguration& supplied,
        const bool sync_flag)
        : config(supplied),
          lanes{supplied.capacity,
                supplied.cancel_reserved_capacity,
                supplied.reconciliation_reserved_capacity},
          sync_on_commit(sync_flag),
          ring(supplied.capacity) {
        if (!lanes.valid()) {
            throw std::invalid_argument("Invalid FileCommitLog capacities");
        }
        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
#if defined(_WIN32)
        if (_wfopen_s(&file, path.c_str(), L"a+b") != 0) {
            file = nullptr;
        }
#else
        file = std::fopen(path.c_str(), "a+b");
#endif
        if (file != nullptr) {
            scan_existing();
        }
    }

    ~Impl() {
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
    }

    [[nodiscard]] static std::uint32_t compute_frame_crc(
        const std::span<const std::byte> header_prefix_44,
        const std::span<const std::byte> payload) noexcept {
        support::Crc32c crc;
        crc.update(header_prefix_44);
        crc.update(payload);
        return crc.finish();
    }

    void cache_entry(
        const CommitReceipt& committed,
        const std::span<const std::byte> payload) noexcept {
        CachedEntry& target =
            ring[static_cast<std::size_t>((committed.commit_seq - 1U) % config.capacity)];
        if (target.occupied) {
            if (target.active) {
                lanes.on_release(target.receipt.lane);
            }
            ++overwritten_records;
            if (first_retained_seq == target.receipt.commit_seq) {
                ++first_retained_seq;
            }
        } else {
            ++retained_count;
            if (first_retained_seq == 0U) {
                first_retained_seq = committed.commit_seq;
            }
        }
        std::memcpy(target.intent.data(), payload.data(), payload.size());
        target.receipt = committed;
        target.occupied = true;
        target.active = true;
        lanes.on_admit(committed.lane);
    }

    void close_fail_closed() noexcept {
        if (file != nullptr) {
            std::fclose(file);
            file = nullptr;
        }
        std::fill(ring.begin(), ring.end(), CachedEntry{});
        lanes.active_normal = 0U;
        lanes.active_cancel = 0U;
        lanes.active_reconciliation = 0U;
        high_water.store(0U, std::memory_order_release);
        acknowledged_through = 0U;
        first_retained_seq = 0U;
        retained_count = 0U;
        overwritten_records = 0U;
        latest_chain_hash = {};
    }

    void scan_existing() noexcept {
        if (std::fseek(file, 0, SEEK_SET) != 0) {
            close_fail_closed();
            return;
        }
        std::array<std::byte, kWalHeaderBytes> header{};
        std::array<std::byte, kMaximumCommitIntentBytes> payload{};
        CommitSeq expected_seq = 1U;
        long valid_offset = 0;
        while (std::fread(header.data(), 1U, kWalHeaderBytes, file) ==
               kWalHeaderBytes) {
            const std::uint32_t magic = get_be32(header.data());
            const std::uint16_t version = get_be16(header.data() + 4U);
            const std::uint8_t lane_raw = std::to_integer<std::uint8_t>(header[6U]);
            const CommitSeq seq = get_be64(header.data() + 8U);
            const std::uint64_t producer_seq = get_be64(header.data() + 16U);
            const std::uint64_t epoch = get_be64(header.data() + 24U);
            const std::uint64_t gen = get_be64(header.data() + 32U);
            const std::uint16_t size = get_be16(header.data() + 40U);
            const std::uint32_t frame_crc = get_be32(header.data() + 44U);
            if (magic != kWalFileMagic || version != kWalFileVersion ||
                lane_raw > 2U || seq != expected_seq || producer_seq == 0U ||
                epoch == 0U || gen == 0U || size == 0U ||
                size > kMaximumCommitIntentBytes) {
                break;
            }
            if (std::fread(payload.data(), 1U, size, file) != size) {
                break;
            }
            const std::span<const std::byte> body{payload.data(), size};
            if (compute_frame_crc({header.data(), 44U}, body) != frame_crc) {
                break;
            }
            // If older records overflow active ring capacity during recovery scan,
            // auto-release the oldest active ring entry so WAL replay scales cleanly.
            if (lanes.active_total() >= config.capacity) {
                CachedEntry& oldest =
                    ring[static_cast<std::size_t>((expected_seq - 1U) % config.capacity)];
                if (oldest.occupied && oldest.active) {
                    oldest.active = false;
                    lanes.on_release(oldest.receipt.lane);
                    acknowledged_through = oldest.receipt.commit_seq;
                }
            }
            const auto lane = static_cast<DurabilityLane>(lane_raw);
            const CommitReceipt receipt = build_receipt(
                seq, lane, producer_seq, epoch, gen, body, latest_chain_hash);
            cache_entry(receipt, body);
            latest_chain_hash = receipt.chain_hash;
            high_water.store(seq, std::memory_order_release);
            valid_offset = std::ftell(file);
            ++expected_seq;
        }
        std::clearerr(file);
        if (valid_offset < 0 || std::fseek(file, 0, SEEK_END) != 0) {
            close_fail_closed();
            return;
        }
        const long end_offset = std::ftell(file);
        if (end_offset < valid_offset) {
            close_fail_closed();
            return;
        }
        if (end_offset > valid_offset) {
            if (std::fflush(file) != 0) {
                close_fail_closed();
                return;
            }
#if defined(_WIN32)
            const int fd = _fileno(file);
            if (fd < 0 || _chsize_s(fd, valid_offset) != 0) {
                close_fail_closed();
                return;
            }
#else
            const int fd = ::fileno(file);
            if (fd < 0 ||
                ::ftruncate(fd, static_cast<off_t>(valid_offset)) != 0) {
                close_fail_closed();
                return;
            }
#endif
            if (std::fseek(file, 0, SEEK_END) != 0) {
                close_fail_closed();
                return;
            }
        }
    }

    [[nodiscard]] const CachedEntry* find_entry(const CommitSeq seq) const noexcept {
        if (seq == 0U || retained_count == 0U || seq < first_retained_seq ||
            seq > high_water.load(std::memory_order_acquire)) {
            return nullptr;
        }
        const CachedEntry& candidate =
            ring[static_cast<std::size_t>((seq - 1U) % config.capacity)];
        return (candidate.occupied && candidate.receipt.commit_seq == seq)
            ? &candidate
            : nullptr;
    }

    [[nodiscard]] CachedEntry* find_entry(const CommitSeq seq) noexcept {
        if (seq == 0U || retained_count == 0U || seq < first_retained_seq ||
            seq > high_water.load(std::memory_order_acquire)) {
            return nullptr;
        }
        CachedEntry& candidate =
            ring[static_cast<std::size_t>((seq - 1U) % config.capacity)];
        return (candidate.occupied && candidate.receipt.commit_seq == seq)
            ? &candidate
            : nullptr;
    }
};

FileCommitLog::FileCommitLog(
    const std::filesystem::path& path,
    const CommitLogConfiguration configuration,
    const bool sync_on_commit)
    : impl_(std::make_unique<Impl>(path, configuration, sync_on_commit)) {}

FileCommitLog::~FileCommitLog() = default;
FileCommitLog::FileCommitLog(FileCommitLog&&) noexcept = default;
FileCommitLog& FileCommitLog::operator=(FileCommitLog&&) noexcept = default;

bool FileCommitLog::is_open() const noexcept {
    return impl_ && impl_->file != nullptr;
}

CommitStatus FileCommitLog::try_commit_sync(
    const DurabilityLane lane,
    const std::uint64_t producer_sequence,
    const std::uint64_t leadership_epoch,
    const std::uint64_t configuration_generation,
    const std::span<const std::byte> intent_bytes,
    CommitReceipt& receipt) noexcept {
    receipt = {};
    if (!is_open()) {
        return CommitStatus::BackendFailure;
    }
    if (!valid_lane(lane) || producer_sequence == 0U ||
        leadership_epoch == 0U || configuration_generation == 0U ||
        intent_bytes.empty()) {
        ++impl_->rejected_commits;
        return CommitStatus::InvalidIntent;
    }
    if (intent_bytes.size() > kMaximumCommitIntentBytes) {
        ++impl_->rejected_commits;
        return CommitStatus::IntentTooLarge;
    }
    const CommitStatus admitted = impl_->lanes.check_admit(lane);
    if (admitted != CommitStatus::Committed) {
        ++impl_->rejected_commits;
        return admitted;
    }

    const CommitSeq next_seq =
        impl_->high_water.load(std::memory_order_relaxed) + 1U;
    Impl::CachedEntry& target =
        impl_->ring[static_cast<std::size_t>((next_seq - 1U) % impl_->config.capacity)];
    if (target.occupied && target.active) {
        ++impl_->rejected_commits;
        return CommitStatus::CapacityExhausted;
    }

    std::array<std::byte, kWalHeaderBytes + kMaximumCommitIntentBytes> frame{};
    put_be32(frame.data(), kWalFileMagic);
    put_be16(frame.data() + 4U, kWalFileVersion);
    frame[6U] = static_cast<std::byte>(static_cast<std::uint8_t>(lane));
    frame[7U] = std::byte{0};
    put_be64(frame.data() + 8U, next_seq);
    put_be64(frame.data() + 16U, producer_sequence);
    put_be64(frame.data() + 24U, leadership_epoch);
    put_be64(frame.data() + 32U, configuration_generation);
    put_be16(frame.data() + 40U, static_cast<std::uint16_t>(intent_bytes.size()));
    put_be16(frame.data() + 42U, 0U);
    const std::uint32_t frame_crc =
        Impl::compute_frame_crc({frame.data(), 44U}, intent_bytes);
    put_be32(frame.data() + 44U, frame_crc);
    std::memcpy(
        frame.data() + kWalHeaderBytes,
        intent_bytes.data(),
        intent_bytes.size());

    const std::size_t total_bytes = kWalHeaderBytes + intent_bytes.size();
    if (std::fwrite(frame.data(), 1U, total_bytes, impl_->file) != total_bytes ||
        std::fflush(impl_->file) != 0) {
        ++impl_->rejected_commits;
        return CommitStatus::BackendFailure;
    }
    if (impl_->sync_on_commit) {
#if defined(_WIN32)
        if (_commit(_fileno(impl_->file)) != 0) {
            ++impl_->rejected_commits;
            return CommitStatus::BackendFailure;
        }
#else
        if (::fsync(fileno(impl_->file)) != 0) {
            ++impl_->rejected_commits;
            return CommitStatus::BackendFailure;
        }
#endif
    }

    const CommitReceipt committed = build_receipt(
        next_seq,
        lane,
        producer_sequence,
        leadership_epoch,
        configuration_generation,
        intent_bytes,
        impl_->latest_chain_hash);
    impl_->cache_entry(committed, intent_bytes);
    impl_->latest_chain_hash = committed.chain_hash;
    impl_->high_water.store(next_seq, std::memory_order_release);
    receipt = committed;
    return CommitStatus::Committed;
}

CommitSeq FileCommitLog::durable_high_water() const noexcept {
    return impl_ ? impl_->high_water.load(std::memory_order_acquire) : 0U;
}

ReadStatus FileCommitLog::read_intent(
    const CommitSeq seq,
    const std::span<std::byte> destination,
    std::size_t& actual_size,
    CommitReceipt& receipt) const noexcept {
    actual_size = 0U;
    receipt = {};
    if (!impl_ || seq == 0U || seq > durable_high_water()) {
        return ReadStatus::InvalidCommitSeq;
    }
    const Impl::CachedEntry* const entry = impl_->find_entry(seq);
    if (entry == nullptr) {
        return ReadStatus::NotRetained;
    }
    const std::span<const std::byte> stored{
        entry->intent.data(), entry->receipt.payload_size};
    if (!verify_commit_receipt(entry->receipt, stored)) {
        return ReadStatus::Corrupt;
    }
    actual_size = stored.size();
    if (destination.size() < stored.size()) {
        return ReadStatus::BufferTooSmall;
    }
    std::memcpy(destination.data(), stored.data(), stored.size());
    receipt = entry->receipt;
    return ReadStatus::Ok;
}

ReplayStatus FileCommitLog::replay(
    const ReplayRange range,
    ICommitReplaySink& sink) const noexcept {
    if (!impl_) {
        return ReplayStatus::InvalidRange;
    }
    const CommitSeq newest = durable_high_water();
    if (newest == 0U) {
        return ReplayStatus::Empty;
    }
    if (range.first_commit_seq == 0U ||
        range.last_commit_seq < range.first_commit_seq) {
        return ReplayStatus::InvalidRange;
    }
    if (range.first_commit_seq < impl_->first_retained_seq ||
        range.last_commit_seq > newest) {
        return ReplayStatus::NotRetained;
    }
    for (CommitSeq seq = range.first_commit_seq; seq <= range.last_commit_seq; ++seq) {
        const Impl::CachedEntry* const entry = impl_->find_entry(seq);
        if (entry == nullptr) {
            return ReplayStatus::NotRetained;
        }
        const std::span<const std::byte> stored{
            entry->intent.data(), entry->receipt.payload_size};
        if (!verify_commit_receipt(entry->receipt, stored)) {
            return ReplayStatus::Corrupt;
        }
        if (!sink.on_commit(entry->receipt, stored)) {
            return ReplayStatus::SinkStopped;
        }
    }
    return ReplayStatus::Ok;
}

AcknowledgeStatus FileCommitLog::acknowledge(
    const CommitSeq through_seq) noexcept {
    if (!impl_ || through_seq == 0U || through_seq > durable_high_water()) {
        return AcknowledgeStatus::InvalidCommitSeq;
    }
    if (through_seq <= impl_->acknowledged_through) {
        return AcknowledgeStatus::Unchanged;
    }
    const CommitSeq start =
        std::max(impl_->acknowledged_through + 1U, impl_->first_retained_seq);
    for (CommitSeq seq = start; seq <= through_seq; ++seq) {
        if (Impl::CachedEntry* const entry = impl_->find_entry(seq);
            entry != nullptr && entry->active) {
            entry->active = false;
            impl_->lanes.on_release(entry->receipt.lane);
        }
    }
    impl_->acknowledged_through = through_seq;
    return AcknowledgeStatus::Advanced;
}

CommitLogMetadata FileCommitLog::metadata() const noexcept {
    CommitLogMetadata out{};
    if (!impl_) {
        return out;
    }
    const CommitSeq newest = durable_high_water();
    out.capacity = impl_->config.capacity;
    out.normal_capacity = impl_->lanes.normal_capacity();
    out.cancel_reserved_capacity = impl_->config.cancel_reserved_capacity;
    out.reconciliation_reserved_capacity =
        impl_->config.reconciliation_reserved_capacity;
    out.retained_records = impl_->retained_count;
    out.protected_normal_records = impl_->lanes.active_normal;
    out.protected_cancel_records = impl_->lanes.active_cancel;
    out.protected_reconciliation_records = impl_->lanes.active_reconciliation;
    out.durable_high_water = newest;
    out.acknowledged_through = impl_->acknowledged_through;
    out.overwritten_records = impl_->overwritten_records;
    out.rejected_commits = impl_->rejected_commits;
    out.retained = RetainedRange{
        impl_->retained_count == 0U,
        impl_->retained_count == 0U ? 0U : impl_->first_retained_seq,
        newest};
    out.latest_chain_hash = impl_->latest_chain_hash;
    return out;
}

}  // namespace sorx::recorder
