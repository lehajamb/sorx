#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace sorx::persistence {

// Encoding uses fixed index storage and the caller's reserved destination.
// Inputs must not overlap destination. On insufficient capacity it is cleared.
class StateDeltaEncoder final {
public:
    bool encode(std::span<const std::byte> base, std::span<const std::byte> next,
                std::vector<std::byte>& destination) noexcept;
    // Fixed-length images only. Twenty header bytes plus at most twelve
    // bytes per touched aligned word, independent of total history size.
    bool encode_words(std::span<const std::byte> base, std::span<const std::byte> next,
                      std::vector<std::byte>& destination) noexcept;

    // Standalone recovery base for zero-rich canonical images. The caller
    // may use the raw image when this complete representation is larger.
    bool encode_base(std::span<const std::byte> image, std::vector<std::byte>& destination) noexcept;

private:
    std::array<std::uint32_t, 4096> anchors_{};
};

// Cold replay. Base may alias result. A malformed patch, a base mismatch or a
// reconstructed image exceeding the journal record limit leaves result intact.
bool apply_state_delta(std::span<const std::byte> base, std::span<const std::byte> patch,
                       std::vector<std::byte>& result);

bool decode_state_base(std::span<const std::byte> packed, std::vector<std::byte>& result);

enum class BaseLoadStatus : std::uint8_t {
    Ok = 0U,
    IncompatibleVersion,
    Corrupt,
};

// Cold-start accumulator supporting canonical SXRS v3 bases, SBP1/SBP2 packed
// bases, and O(delta) SRD2 structured section deltas (plus legacy SDP1/SWP1).
class SegmentedRuntimeImage final {
public:
    [[nodiscard]] BaseLoadStatus load_raw_sxrs(
        std::span<const std::byte> sxrs_bytes,
        std::uint16_t expected_runtime_version);
    [[nodiscard]] BaseLoadStatus load_packed_base(
        std::span<const std::byte> packed_bytes,
        std::uint16_t expected_runtime_version);
    [[nodiscard]] bool apply_delta(
        std::span<const std::byte> delta_bytes,
        std::uint16_t expected_runtime_version);
    [[nodiscard]] bool materialize_sxrs(std::vector<std::byte>& destination) const;
    [[nodiscard]] bool empty() const noexcept { return !has_base_; }
    void clear() noexcept;

private:
    struct FramedSlot final {
        std::uint32_t raw_size{};
        std::vector<std::byte> framed;
    };

    bool has_base_{};
    std::uint16_t runtime_version_{};
    std::uint32_t prefix_len_{};
    std::vector<std::byte> head_;
    std::uint32_t parent_capacity_{};
    std::uint32_t non_empty_parents_{};
    std::vector<FramedSlot> parent_slots_;
    std::uint32_t archived_count_{};
    std::vector<std::byte> archived_packed_stream_;
    std::uint32_t completed_count_{};
    std::vector<std::byte> completed_packed_stream_;
    std::uint32_t exec_table_capacity_{};
    std::uint32_t occupied_execs_{};
    std::vector<FramedSlot> exec_slots_;
    std::uint32_t account_risk_raw_size_{};
    std::vector<std::byte> account_risk_framed_;
};

struct IncrementalCapacities final {
    std::size_t max_head_bytes{};
    std::size_t parent_slot_capacity{};
    std::size_t archived_child_capacity{};
    std::size_t completed_parent_capacity{};
    std::size_t logical_execution_capacity{};
    std::size_t execution_table_capacity{};
    std::size_t max_account_risk_bytes{};
};

// Preallocated single-owner O(delta) state tracker for the runtime coordinator.
// All steady-state prepare, commit, discard, and base/checkpoint materialization
// methods operate strictly within startup-reserved memory (zero heap allocations).
class IncrementalStateTracker final {
public:
    static constexpr std::size_t kMaxRawParentSlotBytes = 5504U;
    static constexpr std::size_t kMaxFramedParentSlotBytes = 5520U;
    static constexpr std::size_t kMaxRawArchivedChildBytes = 496U;
    static constexpr std::size_t kMaxFramedArchivedChildBytes = 512U;
    static constexpr std::size_t kMaxRawCompletedParentBytes = 176U;
    static constexpr std::size_t kMaxFramedCompletedParentBytes = 192U;
    static constexpr std::size_t kMaxRawExecutionSlotBytes = 232U;
    static constexpr std::size_t kMaxFramedExecutionSlotBytes = 248U;

    void reserve(const IncrementalCapacities& capacities);
    [[nodiscard]] bool initialized() const noexcept { return reserved_; }
    [[nodiscard]] bool has_committed_state() const noexcept { return has_committed_; }

    // Seed all 6 sections from an existing canonical SXRS v3 image (startup / reopen).
    [[nodiscard]] bool seed_from_sxrs(
        std::span<const std::byte> sxrs_bytes,
        std::uint16_t expected_runtime_version);

    // Stage a candidate transition without mutating committed sections.
    void begin_stage(
        std::span<const std::byte> runtime_prefix,
        std::span<const std::byte> active_core_head,
        std::uint32_t base_archived_count,
        std::uint32_t base_completed_count) noexcept;
    [[nodiscard]] bool stage_parent_slot(
        std::size_t slot,
        std::span<const std::byte> raw_slot_bytes) noexcept;
    [[nodiscard]] bool stage_archived_child(
        std::span<const std::byte> raw_child_bytes) noexcept;
    [[nodiscard]] bool stage_completed_parent(
        std::span<const std::byte> raw_parent_bytes) noexcept;
    [[nodiscard]] bool stage_execution_slot(
        std::size_t slot,
        std::span<const std::byte> raw_exec_bytes) noexcept;
    [[nodiscard]] bool stage_account_risk(
        std::span<const std::byte> raw_account_risk_bytes) noexcept;

    // Finalize SRD2 delta into pre-reserved delta_out and compute exact O(1)
    // projected raw SXRS and SBP2 packed base byte sizes.
    [[nodiscard]] bool finalize_stage(
        bool starts_new_dispatch,
        std::vector<std::byte>& delta_out) noexcept;

    [[nodiscard]] std::size_t projected_raw_sxrs_bytes() const noexcept {
        return projected_raw_sxrs_bytes_;
    }
    [[nodiscard]] std::size_t projected_packed_base_bytes() const noexcept {
        return projected_packed_base_bytes_;
    }

    // Materialize projected (pre-commit) or committed SBP2 / SXRS images into
    // pre-reserved destination storage without heap allocation.
    [[nodiscard]] bool materialize_projected_packed_base(
        std::vector<std::byte>& destination) const noexcept;
    [[nodiscard]] bool materialize_projected_sxrs(
        std::vector<std::byte>& destination) const noexcept;
    [[nodiscard]] bool materialize_committed_sxrs(
        std::vector<std::byte>& destination) const noexcept;

    void commit_stage() noexcept;
    void discard_stage() noexcept;

private:
    struct StagedSlot final {
        std::uint32_t slot{};
        std::uint16_t raw_size{};
        std::uint16_t framed_size{};
        std::size_t offset{};
    };

    [[nodiscard]] const StagedSlot* find_staged_parent(std::size_t slot) const noexcept;
    [[nodiscard]] const StagedSlot* find_staged_exec(std::size_t slot) const noexcept;

    StateDeltaEncoder encoder_{};
    bool reserved_{};
    bool has_committed_{};
    bool stage_active_{};
    bool stage_valid_{};

    std::uint32_t parent_capacity_{};
    std::uint32_t logical_exec_capacity_{};
    std::uint32_t exec_table_capacity_{};

    // Committed Section 1: Head (prefix + 4 zero placeholder bytes + active core head)
    std::uint32_t committed_prefix_len_{};
    std::uint32_t committed_head_crc_{};
    std::vector<std::byte> committed_head_;
    std::vector<std::byte> committed_head_framed_;

    // Committed Section 2: Parents sparse table
    std::uint32_t committed_non_empty_parents_{};
    std::size_t total_parent_raw_bytes_{};
    std::size_t total_parent_framed_bytes_{};
    std::vector<std::uint64_t> parent_occupancy_bits_;
    std::vector<std::uint16_t> parent_raw_sizes_;
    std::vector<std::uint16_t> parent_framed_sizes_;
    std::vector<std::byte> parent_framed_pool_;

    // Committed Section 3: Archived children append-only stream
    std::uint32_t committed_archived_count_{};
    std::size_t total_archived_raw_bytes_{};
    std::vector<std::byte> archived_packed_stream_;

    // Committed Section 4: Completed parents append-only stream
    std::uint32_t committed_completed_count_{};
    std::size_t total_completed_raw_bytes_{};
    std::vector<std::byte> completed_packed_stream_;

    // Committed Section 5: Executions sparse table
    std::uint32_t committed_occupied_execs_{};
    std::uint32_t next_exec_pool_index_{};
    std::size_t total_exec_raw_bytes_{};
    std::size_t total_exec_framed_bytes_{};
    std::vector<std::uint64_t> exec_occupancy_bits_;
    std::vector<std::uint32_t> exec_slot_to_pool_;
    std::vector<std::uint16_t> exec_raw_sizes_;
    std::vector<std::uint16_t> exec_framed_sizes_;
    std::vector<std::byte> exec_framed_pool_;

    // Committed Section 6: Account risk tail
    std::vector<std::byte> committed_account_risk_raw_;
    std::vector<std::byte> committed_account_risk_framed_;

    // Pre-reserved staging buffers for current transition
    std::uint32_t staged_prefix_len_{};
    std::uint32_t staged_head_crc_{};
    std::uint32_t staged_base_archived_count_{};
    std::uint32_t staged_base_completed_count_{};
    std::vector<std::byte> staged_head_;
    std::vector<std::byte> staged_head_framed_;
    std::vector<std::byte> staged_head_patch_;

    std::vector<StagedSlot> staged_parents_;
    std::vector<std::byte> staged_parents_arena_;

    std::uint16_t staged_archived_appended_{};
    std::size_t staged_archived_raw_bytes_{};
    std::vector<std::byte> staged_archived_arena_;

    std::uint16_t staged_completed_appended_{};
    std::size_t staged_completed_raw_bytes_{};
    std::vector<std::byte> staged_completed_arena_;

    std::vector<StagedSlot> staged_execs_;
    std::vector<std::byte> staged_execs_arena_;

    bool staged_account_risk_changed_{};
    std::vector<std::byte> staged_account_risk_raw_;
    std::vector<std::byte> staged_account_risk_framed_;

    std::vector<std::byte> pack_scratch_;

    std::uint32_t projected_non_empty_parents_{};
    std::uint32_t projected_occupied_execs_{};
    std::size_t projected_parent_raw_bytes_{};
    std::size_t projected_parent_framed_bytes_{};
    std::size_t projected_exec_raw_bytes_{};
    std::size_t projected_exec_framed_bytes_{};
    std::size_t projected_raw_sxrs_bytes_{};
    std::size_t projected_packed_base_bytes_{};
};

} // namespace sorx::persistence
