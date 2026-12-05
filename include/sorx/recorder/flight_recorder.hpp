#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>

namespace sorx::recorder {

using CommitSeq = std::uint64_t;
inline constexpr CommitSeq kInvalidCommitSeq = 0U;

// Hot-path synchronous commit budget: a 1-2 child routing decision or cancel
// intent fits in <= 128 bytes for direct SPI FRAM / compact WAL writes.
inline constexpr std::size_t kHotPathCommitIntentMaxBytes = 128U;
inline constexpr std::size_t kMaximumCommitIntentBytes = 1'024U;
inline constexpr std::size_t kRingFramSlotPayloadBytes =
    kHotPathCommitIntentMaxBytes;
inline constexpr std::size_t kRingFramSlotBytes = 176U;

inline constexpr std::size_t kMaximumDurableBatchBytes = 4U * 1'024U;
inline constexpr std::size_t kMaximumDurableRecordsPerBatch = 32U;

using HashChainDigest = std::array<std::byte, 32U>;

enum class DurabilityLane : std::uint8_t {
    Normal = 0U,
    Cancel = 1U,
    Reconciliation = 2U,
};

struct DurableRecordView final {
    std::uint16_t type{};
    std::uint16_t version{};
    std::span<const std::byte> payload;
};

// Contiguous range of (child_id, dispatch_attempt_id) pairs authorized by one
// parent routing decision or single-child cancel decision.
struct DispatchAuthorization final {
    std::uint64_t first_child_id{};
    std::uint64_t first_attempt_id{};
    std::uint32_t dispatch_count{};

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool authorizes(
        std::uint64_t candidate_child_id,
        std::uint64_t candidate_attempt_id) const noexcept;

    auto operator<=>(const DispatchAuthorization&) const = default;
};

// Fixed-buffer typed record batch for asynchronous TCA export and deterministic
// post-crash replay. Carries no per-frame MAC permits or token ceremony.
class DurableBatch final {
public:
    explicit DurableBatch(
        DurabilityLane lane = DurabilityLane::Normal,
        std::uint64_t producer_sequence = 0U) noexcept;

    [[nodiscard]] bool try_append_record(
        std::uint16_t type,
        std::uint16_t version,
        std::span<const std::byte> payload) noexcept;
    void clear() noexcept;

    [[nodiscard]] DurabilityLane lane() const noexcept;
    [[nodiscard]] std::uint64_t producer_sequence() const noexcept;
    void set_producer_sequence(std::uint64_t value) noexcept;
    [[nodiscard]] std::uint64_t leadership_epoch() const noexcept;
    void set_leadership_epoch(std::uint64_t value) noexcept;
    [[nodiscard]] std::uint64_t configuration_generation() const noexcept;
    void set_configuration_generation(std::uint64_t value) noexcept;
    [[nodiscard]] DispatchAuthorization dispatch_authorization() const noexcept;
    [[nodiscard]] bool set_dispatch_authorization(
        DispatchAuthorization authorization) noexcept;

    [[nodiscard]] std::size_t record_count() const noexcept;
    [[nodiscard]] std::size_t encoded_size() const noexcept;
    [[nodiscard]] std::span<const std::byte> encoded_bytes() const noexcept;
    [[nodiscard]] std::optional<DurableRecordView> record(
        std::size_t index) const noexcept;
    [[nodiscard]] std::uint32_t payload_crc32c() const noexcept;
    [[nodiscard]] bool valid() const noexcept;

private:
    friend class InMemoryCommitLog;

    [[nodiscard]] bool assign_encoded(
        DurabilityLane lane,
        std::uint64_t producer_sequence,
        std::uint64_t leadership_epoch,
        std::uint64_t configuration_generation,
        DispatchAuthorization dispatch_authorization,
        std::uint16_t record_count,
        std::span<const std::byte> bytes) noexcept;

    DurabilityLane lane_{DurabilityLane::Normal};
    std::uint64_t producer_sequence_{};
    std::uint64_t leadership_epoch_{};
    std::uint64_t configuration_generation_{};
    DispatchAuthorization dispatch_authorization_{};
    std::uint16_t record_count_{};
    std::uint32_t encoded_size_{};
    std::array<std::uint32_t, kMaximumDurableRecordsPerBatch> record_offsets_{};
    std::array<std::byte, kMaximumDurableBatchBytes> encoded_{};
};

enum class CommitStatus : std::uint8_t {
    Committed = 0U,
    InvalidIntent,
    IntentTooLarge,
    CapacityReserved,
    CapacityExhausted,
    TornCommitRejected,
    BackendFailure,
};

struct CommitReceipt final {
    CommitSeq commit_seq{};
    std::uint64_t producer_sequence{};
    std::uint64_t leadership_epoch{};
    std::uint64_t configuration_generation{};
    std::uint32_t payload_crc32c{};
    std::uint16_t payload_size{};
    DurabilityLane lane{DurabilityLane::Normal};
    HashChainDigest record_hash{};
    HashChainDigest previous_hash{};
    HashChainDigest chain_hash{};

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return commit_seq != kInvalidCommitSeq && payload_size != 0U &&
               leadership_epoch != 0U && configuration_generation != 0U;
    }

    auto operator<=>(const CommitReceipt&) const = default;
};

static_assert(std::is_trivially_copyable_v<CommitReceipt>);
static_assert(sizeof(CommitReceipt) <= 160U);

enum class ReadStatus : std::uint8_t {
    Ok = 0U,
    InvalidCommitSeq,
    NotRetained,
    BufferTooSmall,
    Corrupt,
};

struct ReplayRange final {
    CommitSeq first_commit_seq{};
    CommitSeq last_commit_seq{};
};

enum class ReplayStatus : std::uint8_t {
    Ok = 0U,
    Empty,
    InvalidRange,
    NotRetained,
    Corrupt,
    SinkStopped,
};

class ICommitReplaySink {
public:
    virtual ~ICommitReplaySink() = default;
    [[nodiscard]] virtual bool on_commit(
        const CommitReceipt& receipt,
        std::span<const std::byte> intent_bytes) noexcept = 0;
};

struct RetainedRange final {
    bool empty{true};
    CommitSeq first_commit_seq{};
    CommitSeq last_commit_seq{};
};

struct CommitLogMetadata final {
    std::size_t capacity{};
    std::size_t normal_capacity{};
    std::size_t cancel_reserved_capacity{};
    std::size_t reconciliation_reserved_capacity{};
    std::size_t retained_records{};
    std::size_t protected_normal_records{};
    std::size_t protected_cancel_records{};
    std::size_t protected_reconciliation_records{};
    CommitSeq durable_high_water{};
    CommitSeq acknowledged_through{};
    std::uint64_t overwritten_records{};
    std::uint64_t rejected_commits{};
    RetainedRange retained{};
    HashChainDigest latest_chain_hash{};
};

enum class AcknowledgeStatus : std::uint8_t {
    Advanced = 0U,
    Unchanged,
    InvalidCommitSeq,
};

struct CommitLogConfiguration final {
    std::size_t capacity{64U};
    std::size_t cancel_reserved_capacity{4U};
    std::size_t reconciliation_reserved_capacity{4U};
    bool capture_tca_batches{true};
};

// Minimal zero-allocation synchronous commit-before-TX interface.
class ICommitLog {
public:
    virtual ~ICommitLog() = default;

    [[nodiscard]] virtual CommitStatus try_commit_sync(
        DurabilityLane lane,
        std::uint64_t producer_sequence,
        std::uint64_t leadership_epoch,
        std::uint64_t configuration_generation,
        std::span<const std::byte> intent_bytes,
        CommitReceipt& receipt) noexcept = 0;

    [[nodiscard]] CommitSeq commit_sync(
        const std::span<const std::byte> intent_bytes,
        const DurabilityLane lane = DurabilityLane::Normal,
        const std::uint64_t producer_sequence = 1U,
        const std::uint64_t leadership_epoch = 1U,
        const std::uint64_t configuration_generation = 1U) noexcept {
        CommitReceipt receipt{};
        const CommitStatus status = try_commit_sync(
            lane,
            producer_sequence,
            leadership_epoch,
            configuration_generation,
            intent_bytes,
            receipt);
        return status == CommitStatus::Committed ? receipt.commit_seq
                                                 : kInvalidCommitSeq;
    }

    [[nodiscard]] virtual CommitSeq durable_high_water() const noexcept = 0;

    [[nodiscard]] virtual ReadStatus read_intent(
        CommitSeq seq,
        std::span<std::byte> destination,
        std::size_t& actual_size,
        CommitReceipt& receipt) const noexcept = 0;

    [[nodiscard]] virtual ReplayStatus replay(
        ReplayRange range,
        ICommitReplaySink& sink) const noexcept = 0;

    [[nodiscard]] virtual AcknowledgeStatus acknowledge(
        CommitSeq through_seq) noexcept = 0;

    [[nodiscard]] virtual bool captures_tca_batches() const noexcept {
        return false;
    }

    virtual void export_tca_batch(
        const CommitReceipt& receipt,
        const DurableBatch& batch) noexcept {
        static_cast<void>(receipt);
        static_cast<void>(batch);
    }

    [[nodiscard]] virtual ReadStatus read_tca_batch(
        const CommitSeq seq,
        DurableBatch& batch,
        CommitReceipt& receipt) const noexcept {
        static_cast<void>(seq);
        static_cast<void>(batch);
        static_cast<void>(receipt);
        return ReadStatus::NotRetained;
    }

    [[nodiscard]] virtual CommitLogMetadata metadata() const noexcept = 0;
};

// Deterministic pre-allocated RAM commit log for unit tests and replay checks.
class InMemoryCommitLog final : public ICommitLog {
public:
    explicit InMemoryCommitLog(CommitLogConfiguration configuration = {});
    ~InMemoryCommitLog() override;

    InMemoryCommitLog(const InMemoryCommitLog&) = delete;
    InMemoryCommitLog& operator=(const InMemoryCommitLog&) = delete;
    InMemoryCommitLog(InMemoryCommitLog&&) noexcept;
    InMemoryCommitLog& operator=(InMemoryCommitLog&&) noexcept;

    [[nodiscard]] CommitStatus try_commit_sync(
        DurabilityLane lane,
        std::uint64_t producer_sequence,
        std::uint64_t leadership_epoch,
        std::uint64_t configuration_generation,
        std::span<const std::byte> intent_bytes,
        CommitReceipt& receipt) noexcept override;

    [[nodiscard]] CommitSeq durable_high_water() const noexcept override;

    [[nodiscard]] ReadStatus read_intent(
        CommitSeq seq,
        std::span<std::byte> destination,
        std::size_t& actual_size,
        CommitReceipt& receipt) const noexcept override;

    [[nodiscard]] ReplayStatus replay(
        ReplayRange range,
        ICommitReplaySink& sink) const noexcept override;

    [[nodiscard]] AcknowledgeStatus acknowledge(
        CommitSeq through_seq) noexcept override;

    [[nodiscard]] bool captures_tca_batches() const noexcept override;

    void export_tca_batch(
        const CommitReceipt& receipt,
        const DurableBatch& batch) noexcept override;

    [[nodiscard]] ReadStatus read_tca_batch(
        CommitSeq seq,
        DurableBatch& batch,
        CommitReceipt& receipt) const noexcept override;

    [[nodiscard]] CommitLogMetadata metadata() const noexcept override;

    void set_next_commit_fault_for_testing(CommitStatus fault) noexcept;
    [[nodiscard]] bool corrupt_intent_for_testing(
        CommitSeq seq,
        std::size_t byte_offset) noexcept;
    [[nodiscard]] bool corrupt_tca_batch_for_testing(
        CommitSeq seq,
        std::size_t byte_offset) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Fixed-slot (176 B slot / 128 B inline intent payload) circular commit log
// designed for memory-mapped SPI FRAM or battery-backed SRAM buffers.
class RingFramCommitLog final : public ICommitLog {
public:
    explicit RingFramCommitLog(CommitLogConfiguration configuration);
    RingFramCommitLog(
        std::span<std::byte> external_storage,
        std::size_t cancel_reserved_capacity,
        std::size_t reconciliation_reserved_capacity,
        bool recover_existing = false);
    ~RingFramCommitLog() override;

    RingFramCommitLog(const RingFramCommitLog&) = delete;
    RingFramCommitLog& operator=(const RingFramCommitLog&) = delete;
    RingFramCommitLog(RingFramCommitLog&&) noexcept;
    RingFramCommitLog& operator=(RingFramCommitLog&&) noexcept;

    [[nodiscard]] CommitStatus try_commit_sync(
        DurabilityLane lane,
        std::uint64_t producer_sequence,
        std::uint64_t leadership_epoch,
        std::uint64_t configuration_generation,
        std::span<const std::byte> intent_bytes,
        CommitReceipt& receipt) noexcept override;

    [[nodiscard]] CommitSeq durable_high_water() const noexcept override;

    [[nodiscard]] ReadStatus read_intent(
        CommitSeq seq,
        std::span<std::byte> destination,
        std::size_t& actual_size,
        CommitReceipt& receipt) const noexcept override;

    [[nodiscard]] ReplayStatus replay(
        ReplayRange range,
        ICommitReplaySink& sink) const noexcept override;

    [[nodiscard]] AcknowledgeStatus acknowledge(
        CommitSeq through_seq) noexcept override;

    [[nodiscard]] CommitLogMetadata metadata() const noexcept override;

    [[nodiscard]] std::span<const std::byte> raw_storage() const noexcept;
    [[nodiscard]] bool tear_slot_for_testing(CommitSeq seq) noexcept;
    [[nodiscard]] bool corrupt_slot_payload_for_testing(
        CommitSeq seq,
        std::size_t byte_offset) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Synchronous append-only WAL file commit log with pre-allocated slot index and
// automatic CRC32C recovery scan on reopen.
class FileCommitLog final : public ICommitLog {
public:
    FileCommitLog(
        const std::filesystem::path& path,
        CommitLogConfiguration configuration = {},
        bool sync_on_commit = true);
    ~FileCommitLog() override;

    FileCommitLog(const FileCommitLog&) = delete;
    FileCommitLog& operator=(const FileCommitLog&) = delete;
    FileCommitLog(FileCommitLog&&) noexcept;
    FileCommitLog& operator=(FileCommitLog&&) noexcept;

    [[nodiscard]] bool is_open() const noexcept;

    [[nodiscard]] CommitStatus try_commit_sync(
        DurabilityLane lane,
        std::uint64_t producer_sequence,
        std::uint64_t leadership_epoch,
        std::uint64_t configuration_generation,
        std::span<const std::byte> intent_bytes,
        CommitReceipt& receipt) noexcept override;

    [[nodiscard]] CommitSeq durable_high_water() const noexcept override;

    [[nodiscard]] ReadStatus read_intent(
        CommitSeq seq,
        std::span<std::byte> destination,
        std::size_t& actual_size,
        CommitReceipt& receipt) const noexcept override;

    [[nodiscard]] ReplayStatus replay(
        ReplayRange range,
        ICommitReplaySink& sink) const noexcept override;

    [[nodiscard]] AcknowledgeStatus acknowledge(
        CommitSeq through_seq) noexcept override;

    [[nodiscard]] CommitLogMetadata metadata() const noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::uint32_t crc32c(
    std::span<const std::byte> bytes) noexcept;

[[nodiscard]] HashChainDigest compute_commit_record_hash(
    CommitSeq commit_seq,
    DurabilityLane lane,
    std::uint64_t producer_sequence,
    std::uint64_t leadership_epoch,
    std::uint64_t configuration_generation,
    std::uint32_t payload_crc32c,
    std::span<const std::byte> intent_bytes) noexcept;

[[nodiscard]] HashChainDigest compute_commit_chain_hash(
    const HashChainDigest& previous_hash,
    const HashChainDigest& record_hash) noexcept;

[[nodiscard]] bool verify_commit_receipt(
    const CommitReceipt& receipt,
    std::span<const std::byte> intent_bytes) noexcept;

}  // namespace sorx::recorder
