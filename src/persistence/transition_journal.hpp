#pragma once

#include "sorx/persistence/journal.hpp"
#include "sorx/recorder/flight_recorder.hpp"

namespace sorx::persistence {

class TransitionCapacityExceeded final : public PersistenceError {
public:
    using PersistenceError::PersistenceError;
};

// Both media commit one complete group of runtime records before egress.
// Only an explicitly marked self-contained recovery base can retire earlier
// groups. Deltas remain protected with their preceding base.
class TransitionJournal final {
public:
    TransitionJournal(std::filesystem::path path, JournalHeader header,
                      std::unique_ptr<recorder::ICommitLog> log);
    [[nodiscard]] BatchCommit append_batch(std::span<const RecordView> records,
                                           recorder::DurabilityLane lane, bool establishes_recovery_base);
    // Physical preflight on the single writer. A bounded group needs all payload
    // fragments plus its completion marker before any slot may be committed.
    [[nodiscard]] static std::size_t slots_for_payload(std::size_t record_count,
                                                       std::size_t total_payload_bytes) noexcept;
    [[nodiscard]] static std::size_t slots_for_records(std::span<const RecordView> records,
                                                       std::size_t additional_payload_bytes = 0) noexcept;
    [[nodiscard]] bool can_append(std::span<const RecordView> records, recorder::DurabilityLane lane,
                                  std::size_t reserve_normal_slots_after = 0,
                                  bool establishes_recovery_base = false,
                                  std::size_t reserve_normal_slots_before_base = 0) const noexcept;
    [[nodiscard]] bool can_append_with_base_bytes(
        std::span<const RecordView> audit_records,
        std::size_t base_payload_bytes,
        recorder::DurabilityLane lane,
        std::size_t reserve_normal_slots_after = 0,
        bool establishes_recovery_base = true,
        std::size_t reserve_normal_slots_before_base = 0) const noexcept;
    [[nodiscard]] bool can_admit_new(std::span<const RecordView> full_records,
                                     std::size_t reserve_normal_slots_after, std::size_t lifecycle_growth_bytes,
                                     std::size_t reserve_normal_slots_before_base = 0) const noexcept;
    [[nodiscard]] bool can_admit_new_with_base_bytes(
        std::span<const RecordView> audit_records,
        std::size_t base_payload_bytes,
        std::size_t reserve_normal_slots_after,
        std::size_t lifecycle_growth_bytes,
        std::size_t reserve_normal_slots_before_base = 0) const noexcept;
    [[nodiscard]] bool should_refresh_base(std::span<const RecordView> full_records,
                                           std::span<const RecordView> delta_records,
                                           recorder::DurabilityLane lane,
                                           std::size_t reserve_normal_slots_after = 0,
                                           std::size_t reserve_normal_slots_before_base = 0,
                                           std::size_t lifecycle_growth_bytes = 0) const noexcept;
    [[nodiscard]] bool should_refresh_base_with_base_bytes(
        std::span<const RecordView> audit_records,
        std::size_t base_payload_bytes,
        std::span<const RecordView> delta_records,
        recorder::DurabilityLane lane,
        std::size_t reserve_normal_slots_after = 0,
        std::size_t reserve_normal_slots_before_base = 0,
        std::size_t lifecycle_growth_bytes = 0) const noexcept;
    [[nodiscard]] ReplayResult replay();
    [[nodiscard]] bool bounded() const noexcept { return log_ != nullptr; }
    [[nodiscard]] const JournalHeader& header() const noexcept { return header_; }

private:
    JournalHeader header_;
    std::optional<Journal> file_;
    std::unique_ptr<recorder::ICommitLog> log_;
    recorder::HashChainDigest identity_{};
    ByteBuffer encoded_;
    std::uint64_t next_batch_{1};
    std::uint64_t next_record_{1};
};

} // namespace sorx::persistence
