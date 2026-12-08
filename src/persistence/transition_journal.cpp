#include "transition_journal.hpp"

#include "sorx/support/endian_io.hpp"
#include "sorx/support/sha256.hpp"

#include <algorithm>
#include <limits>

namespace sorx::persistence {
namespace {
using namespace recorder;
using namespace support;
using Slot = std::array<std::byte, kRingFramSlotPayloadBytes>;
constexpr std::byte fragment{0x44};
constexpr std::array marker_magic{std::byte{'S'}, std::byte{'X'}, std::byte{'T'}, std::byte{1}};
constexpr std::size_t fragment_size = kRingFramSlotPayloadBytes - 1;
constexpr std::size_t record_header = 16;  // type, version, ingress sequence, payload size
constexpr std::size_t marker_size = 65;    // magic, config digest, first slot, first record, count, size, CRC, base flag

std::size_t free_for(const CommitLogMetadata& meta, DurabilityLane lane) noexcept {
    if (lane != DurabilityLane::Normal && lane != DurabilityLane::Cancel &&
        lane != DurabilityLane::Reconciliation) return 0;
    const auto normal = meta.protected_normal_records;
    const auto cancel = meta.protected_cancel_records;
    const auto recovery = meta.protected_reconciliation_records;
    const auto free = meta.capacity - normal - cancel - recovery;
    const auto reserved = [](std::size_t target, std::size_t used) {
        return target - std::min(target, used);
    };
    if (lane == DurabilityLane::Reconciliation) {
        const auto above_cancel = reserved(free, reserved(meta.cancel_reserved_capacity, cancel));
        return std::min(free, std::max(above_cancel, reserved(meta.reconciliation_reserved_capacity, recovery)));
    }
    const auto after_recovery = reserved(free, reserved(meta.reconciliation_reserved_capacity, recovery));
    if (lane == DurabilityLane::Cancel) return after_recovery;
    return std::min(reserved(meta.normal_capacity, normal),
                    reserved(after_recovery, reserved(meta.cancel_reserved_capacity, cancel)));
}

CommitLogMetadata after_commit(CommitLogMetadata meta, DurabilityLane lane, std::size_t slots, bool base) noexcept {
    if (base) {
        meta.protected_normal_records = 0;
        meta.protected_cancel_records = 0;
        meta.protected_reconciliation_records = 0;
    }
    switch (lane) {
        case DurabilityLane::Normal: meta.protected_normal_records += slots; break;
        case DurabilityLane::Cancel: meta.protected_cancel_records += slots; break;
        case DurabilityLane::Reconciliation: meta.protected_reconciliation_records += slots; break;
    }
    return meta;
}

bool fits(const CommitLogMetadata& meta, DurabilityLane lane, std::size_t slots, bool base,
          std::size_t held, std::size_t prior_held = 0) noexcept {
    if (!slots || slots > free_for(meta, lane) || slots >= UINT64_MAX - meta.durable_high_water) return false;
    // A torn marker leaves its unsealed payload fragments protected beside
    // the old chain. Existing child authorizations must survive that window.
    if (base && prior_held &&
        free_for(after_commit(meta, lane, slots - 1, false), DurabilityLane::Normal) < prior_held) return false;
    return !held || free_for(after_commit(meta, lane, slots, base), DurabilityLane::Normal) >= held;
}

std::span<const std::byte> read_slot(const ICommitLog& log, CommitSeq seq, Slot& slot,
                                     CommitReceipt& receipt) {
    std::size_t length{};
    if (log.read_intent(seq, slot, length, receipt) != ReadStatus::Ok ||
        receipt.commit_seq != seq || length == 0 || length > slot.size()) {
        throw JournalCorruption("cannot read committed transition slot");
    }
    return {slot.data(), length};
}
} // namespace

TransitionJournal::TransitionJournal(std::filesystem::path path, JournalHeader header,
                                     std::unique_ptr<recorder::ICommitLog> log)
    : header_(std::move(header)), log_(std::move(log)) {
    if (!log_) {
        file_.emplace(std::move(path), header_);
        return;
    }
    CanonicalWriter identity;
    identity.write_u32(header_.schema_version);
    identity.write_string(header_.account_context);
    identity.write_bytes(header_.route_critical_hash);
    identity_ = support::sha256(identity.bytes());
    const auto capacity = log_->metadata().capacity;
    if (capacity < 2 || capacity > UINT32_MAX / fragment_size)
        throw EncodingError("invalid bounded transition log capacity");
    encoded_.reserve((capacity - 1) * fragment_size);
}

std::size_t TransitionJournal::slots_for_payload(std::size_t record_count, std::size_t total_payload_bytes) noexcept {
    if (!record_count || record_count > UINT32_MAX / record_header) return 0;
    const auto headers = record_header * record_count;
    if (total_payload_bytes > UINT32_MAX - headers) return 0;
    // Records pack contiguously, followed by one separate completion marker.
    return 2 + (headers + total_payload_bytes - 1) / fragment_size;
}

std::size_t TransitionJournal::slots_for_records(std::span<const RecordView> records,
                                                std::size_t additional_payload_bytes) noexcept {
    if (additional_payload_bytes > UINT32_MAX) return 0;
    auto payload = additional_payload_bytes;
    for (const auto& record : records) {
        if (!record.type || !record.version || record.payload.size() > UINT32_MAX - payload) return 0;
        payload += record.payload.size();
    }
    return slots_for_payload(records.size(), payload);
}

namespace {

std::size_t slots_for_audit_and_base(
    const std::span<const RecordView> audit_records,
    const std::size_t base_payload_bytes,
    const std::size_t additional_payload_bytes = 0U) noexcept {
    if (base_payload_bytes > UINT32_MAX ||
        additional_payload_bytes > UINT32_MAX - base_payload_bytes) {
        return 0U;
    }
    std::size_t payload = base_payload_bytes + additional_payload_bytes;
    for (const auto& record : audit_records) {
        if (!record.type || !record.version || record.payload.size() > UINT32_MAX - payload) {
            return 0U;
        }
        payload += record.payload.size();
    }
    if (audit_records.size() >= SIZE_MAX) return 0U;
    return TransitionJournal::slots_for_payload(audit_records.size() + 1U, payload);
}

}  // namespace

bool TransitionJournal::can_append(std::span<const RecordView> records, DurabilityLane lane,
                                   std::size_t held, bool base, std::size_t prior_held) const noexcept {
    const auto needed = slots_for_records(records);
    if (!needed || next_batch_ == UINT64_MAX || records.size() > UINT64_MAX - next_record_) return false;
    if (file_) return true;
    return fits(log_->metadata(), lane, needed, base, held, prior_held);
}

bool TransitionJournal::can_append_with_base_bytes(
    const std::span<const RecordView> audit_records,
    const std::size_t base_payload_bytes,
    const DurabilityLane lane,
    const std::size_t held,
    const bool base,
    const std::size_t prior_held) const noexcept {
    const auto needed = slots_for_audit_and_base(audit_records, base_payload_bytes);
    const std::size_t total_records = audit_records.size() + 1U;
    if (!needed || next_batch_ == UINT64_MAX || total_records > UINT64_MAX - next_record_) {
        return false;
    }
    if (file_) return true;
    return fits(log_->metadata(), lane, needed, base, held, prior_held);
}

bool TransitionJournal::can_admit_new(std::span<const RecordView> full_records, std::size_t held,
                                      std::size_t lifecycle_growth_bytes, std::size_t prior_held) const noexcept {
    const auto full = slots_for_records(full_records);
    if (!full || next_batch_ == UINT64_MAX || full_records.size() > UINT64_MAX - next_record_) return false;
    if (file_) return true;
    const auto meta = log_->metadata();
    if (!fits(meta, DurabilityLane::Normal, full, true, held, prior_held) || held > meta.normal_capacity)
        return false;
    // The projected terminal image must still be replaceable while its
    // predecessor is protected, including all promised normal dispatch slots.
    const auto future = slots_for_records(full_records, lifecycle_growth_bytes);
    return future && future <= (meta.normal_capacity - held) / 2;
}

bool TransitionJournal::can_admit_new_with_base_bytes(
    const std::span<const RecordView> audit_records,
    const std::size_t base_payload_bytes,
    const std::size_t held,
    const std::size_t lifecycle_growth_bytes,
    const std::size_t prior_held) const noexcept {
    const auto full = slots_for_audit_and_base(audit_records, base_payload_bytes);
    const std::size_t total_records = audit_records.size() + 1U;
    if (!full || next_batch_ == UINT64_MAX || total_records > UINT64_MAX - next_record_) {
        return false;
    }
    if (file_) return true;
    const auto meta = log_->metadata();
    if (!fits(meta, DurabilityLane::Normal, full, true, held, prior_held) ||
        held > meta.normal_capacity) {
        return false;
    }
    const auto future =
        slots_for_audit_and_base(audit_records, base_payload_bytes, lifecycle_growth_bytes);
    return future && future <= (meta.normal_capacity - held) / 2;
}

bool TransitionJournal::should_refresh_base(std::span<const RecordView> full_records,
                                             std::span<const RecordView> delta_records,
                                             DurabilityLane lane, std::size_t held, std::size_t prior_held,
                                             std::size_t lifecycle_growth_bytes) const noexcept {
    if (file_) return false;
    if (next_batch_ == 1) return true;
    const auto full = slots_for_records(full_records);
    const auto delta = slots_for_records(delta_records);
    const auto meta = log_->metadata();
    if (!fits(meta, lane, delta, false, held)) return true;
    // A dispatch can spend a normal reservation made at parent admission.
    // Its compact update stays valid when a standalone base cannot coexist.
    if (!fits(meta, lane, full, true, held, prior_held)) return false;
    // Refresh before the next delta can strand the only protected recovery
    // chain. The normal lane must retain capacity owed to accepted children.
    const auto projected = after_commit(meta, lane, delta, false);
    const auto compacted = after_commit(meta, lane, full, true);
    const auto future = slots_for_records(full_records, lifecycle_growth_bytes);
    if (future && !fits(projected, DurabilityLane::Normal, future, true, held, held) &&
        fits(compacted, DurabilityLane::Normal, future, true, held, held)) {
        // Preserve the ability to rotate on the normal lane regardless of
        // which event arrived. Keep each critical lane's reserved headroom.
        if (free_for(compacted, DurabilityLane::Cancel) >=
                std::min(meta.cancel_reserved_capacity, free_for(projected, DurabilityLane::Cancel)) &&
            free_for(compacted, DurabilityLane::Reconciliation) >=
                std::min(meta.reconciliation_reserved_capacity, free_for(projected, DurabilityLane::Reconciliation)))
            return true;
    }
    if (lane != DurabilityLane::Normal) {
        // A sparse chain can be much smaller than a fresh image. Spending a
        // critical lane on that image must not crowd out a later cancel,
        // reconciliation, or normal authorization when the delta fits.
        for (auto scope : {DurabilityLane::Normal, DurabilityLane::Cancel, DurabilityLane::Reconciliation}) {
            if (free_for(compacted, scope) < free_for(projected, scope)) return false;
        }
        if (free_for(projected, DurabilityLane::Normal) < full &&
            free_for(compacted, DurabilityLane::Normal) > free_for(projected, DurabilityLane::Normal)) return true;
    }
    return full >= free_for(projected, lane);
}

bool TransitionJournal::should_refresh_base_with_base_bytes(
    const std::span<const RecordView> audit_records,
    const std::size_t base_payload_bytes,
    const std::span<const RecordView> delta_records,
    const DurabilityLane lane,
    const std::size_t held,
    const std::size_t prior_held,
    const std::size_t lifecycle_growth_bytes) const noexcept {
    if (file_) return false;
    if (next_batch_ == 1) return true;
    const auto full = slots_for_audit_and_base(audit_records, base_payload_bytes);
    const auto delta = slots_for_records(delta_records);
    const auto meta = log_->metadata();
    if (!fits(meta, lane, delta, false, held)) return true;
    if (!fits(meta, lane, full, true, held, prior_held)) return false;
    const auto projected = after_commit(meta, lane, delta, false);
    const auto compacted = after_commit(meta, lane, full, true);
    const auto future =
        slots_for_audit_and_base(audit_records, base_payload_bytes, lifecycle_growth_bytes);
    if (future && !fits(projected, DurabilityLane::Normal, future, true, held, held) &&
        fits(compacted, DurabilityLane::Normal, future, true, held, held)) {
        if (free_for(compacted, DurabilityLane::Cancel) >=
                std::min(meta.cancel_reserved_capacity, free_for(projected, DurabilityLane::Cancel)) &&
            free_for(compacted, DurabilityLane::Reconciliation) >=
                std::min(meta.reconciliation_reserved_capacity, free_for(projected, DurabilityLane::Reconciliation))) {
            return true;
        }
    }
    if (lane != DurabilityLane::Normal) {
        for (auto scope : {DurabilityLane::Normal, DurabilityLane::Cancel, DurabilityLane::Reconciliation}) {
            if (free_for(compacted, scope) < free_for(projected, scope)) return false;
        }
        if (free_for(projected, DurabilityLane::Normal) < full &&
            free_for(compacted, DurabilityLane::Normal) > free_for(projected, DurabilityLane::Normal)) {
            return true;
        }
    }
    return full >= free_for(projected, lane);
}

BatchCommit TransitionJournal::append_batch(std::span<const RecordView> records, DurabilityLane lane,
                                           bool establishes_recovery_base) {
    if (file_) return file_->append_views(records);
    if (next_batch_ == 1 && !establishes_recovery_base)
        throw EncodingError("first bounded transition must establish a recovery base");
    if (records.empty() || records.size() > UINT32_MAX || next_batch_ == UINT64_MAX ||
        records.size() > UINT64_MAX - next_record_) throw EncodingError("transition count overflow");
    const auto meta = log_->metadata();
    const auto needed = slots_for_records(records);
    if (!needed) throw EncodingError("invalid bounded transition record");
    if (needed > free_for(meta, lane)) throw TransitionCapacityExceeded("transition exceeds available durability lane");
    encoded_.clear();
    for (const auto& record : records) {
        const auto pos = encoded_.size();
        encoded_.resize(pos + record_header + record.payload.size());
        auto* p = encoded_.data() + pos;
        put_be16(p, record.type);
        put_be16(p + 2, record.version);
        put_be64(p + 4, record.core_ingress_sequence);
        put_be32(p + 12, static_cast<std::uint32_t>(record.payload.size()));
        std::copy(record.payload.begin(), record.payload.end(), p + record_header);
    }
    const auto first = meta.durable_high_water + 1;
    const auto fragments = (encoded_.size() + fragment_size - 1) / fragment_size;
    if (!first || fragments >= UINT64_MAX - first) throw EncodingError("transition sequence exhausted");
    auto sequence = first;
    const auto commit = [&](std::span<const std::byte> bytes) {
        CommitReceipt receipt;
        if (log_->try_commit_sync(lane, next_batch_, 1, 1, bytes, receipt) != CommitStatus::Committed ||
            receipt.commit_seq != sequence++ || !verify_commit_receipt(receipt, bytes))
            throw JournalIoError("transition slot did not commit");
    };
    Slot slot{};
    slot[0] = fragment;
    for (std::size_t offset = 0; offset < encoded_.size(); offset += fragment_size) {
        const auto n = std::min(fragment_size, encoded_.size() - offset);
        std::copy_n(encoded_.data() + offset, n, slot.data() + 1);
        commit({slot.data(), n + 1});
    }
    std::copy(marker_magic.begin(), marker_magic.end(), slot.begin());
    std::copy(identity_.begin(), identity_.end(), slot.begin() + 4);
    put_be64(slot.data() + 36, first);
    put_be64(slot.data() + 44, next_record_);
    put_be32(slot.data() + 52, static_cast<std::uint32_t>(records.size()));
    put_be32(slot.data() + 56, static_cast<std::uint32_t>(encoded_.size()));
    put_be32(slot.data() + 60, crc32c(encoded_));
    slot[64] = static_cast<std::byte>(establishes_recovery_base);
    commit({slot.data(), marker_size});
    if (establishes_recovery_base && first > 1) (void)log_->acknowledge(first - 1);
    BatchCommit result{next_batch_++, next_record_, next_record_ + records.size() - 1,
                       static_cast<std::uint32_t>(records.size())};
    next_record_ += records.size();
    return result;
}

ReplayResult TransitionJournal::replay() {
    if (file_) return file_->replay();
    ReplayResult result;
    result.header = header_;
    const auto range = log_->metadata().retained;
    if (range.empty) return result;
    Slot slot{};
    CommitReceipt receipt{};
    // Collect complete groups back to their last self-contained base. Ignore
    // unsealed fragments between groups or at the tail after a process crash.
    std::uint64_t newer_batch{};
    std::uint64_t newer_first_record{};
    for (auto seq = range.last_commit_seq; seq >= range.first_commit_seq; --seq) {
        auto bytes = read_slot(*log_, seq, slot, receipt);
        if (bytes[0] == fragment) continue;
        if (bytes.size() != marker_size || !std::equal(marker_magic.begin(), marker_magic.end(), bytes.begin()))
            throw JournalCorruption("invalid transition completion marker");
        if (!std::equal(identity_.begin(), identity_.end(), bytes.begin() + 4))
            throw IncompatibleJournal("transition log configuration differs");
        const auto first = get_be64(bytes.data() + 36);
        const auto record_id = get_be64(bytes.data() + 44);
        const auto count = get_be32(bytes.data() + 52);
        const auto size = get_be32(bytes.data() + 56);
        const auto crc = get_be32(bytes.data() + 60);
        const auto base = to_u8(bytes[64]);
        const auto batch = receipt.producer_sequence;
        if (first < range.first_commit_seq || first >= seq || !count || !record_id || !batch ||
            base > 1 || batch == UINT64_MAX || count > UINT64_MAX - record_id || size > encoded_.capacity() ||
            seq - first != (std::uint64_t{size} + fragment_size - 1) / fragment_size)
            throw JournalCorruption("invalid transition completion range");
        if (newer_batch != 0 && (batch + 1 != newer_batch || record_id + count != newer_first_record))
            throw JournalCorruption("missing committed transition after recovery base");
        if (newer_batch == 0) {
            result.next_batch_id = batch + 1;
            result.next_record_id = record_id + count;
            result.last_batch_id = batch;
            result.last_record_id = result.next_record_id - 1;
        }
        newer_batch = batch;
        newer_first_record = record_id;
        encoded_.clear();
        for (auto i = first; i < seq; ++i) {
            bytes = read_slot(*log_, i, slot, receipt);
            const auto need = std::min(fragment_size, size - encoded_.size());
            if (bytes[0] != fragment || receipt.producer_sequence != batch || bytes.size() != need + 1)
                throw JournalCorruption("missing transition fragment");
            encoded_.insert(encoded_.end(), bytes.begin() + 1, bytes.end());
        }
        if (crc32c(encoded_) != crc) throw JournalCorruption("transition checksum mismatch");
        std::span<const std::byte> input = encoded_;
        const auto group_offset = result.records.size();
        for (std::uint32_t i = 0; i < count; ++i) {
            if (input.size() < record_header) throw JournalCorruption("short transition record");
            const auto len = get_be32(input.data() + 12);
            if (len > input.size() - record_header) throw JournalCorruption("truncated transition payload");
            auto payload = input.subspan(record_header, len);
            result.records.push_back({get_be16(input.data()), get_be16(input.data() + 2),
                record_id + i, batch, get_be64(input.data() + 4), {payload.begin(), payload.end()}});
            input = input.subspan(record_header + len);
        }
        if (!input.empty()) throw JournalCorruption("trailing transition payload");
        std::reverse(result.records.begin() + static_cast<std::ptrdiff_t>(group_offset), result.records.end());
        if (base) {
            std::reverse(result.records.begin(), result.records.end());
            next_batch_ = result.next_batch_id;
            next_record_ = result.next_record_id;
            if (first > 1) (void)log_->acknowledge(first - 1);
            return result;
        }
        seq = first; // The loop step moves to the preceding physical slot.
    }
    if (newer_batch || range.first_commit_seq != 1 || receipt.producer_sequence != 1)
        throw JournalCorruption("no recoverable transition remains in bounded log");
    (void)log_->acknowledge(range.last_commit_seq); // Only a torn initial transaction.
    return result;
}
} // namespace sorx::persistence
