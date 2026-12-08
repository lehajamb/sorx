#include "state_delta.hpp"

#include "sorx/support/crc32c.hpp"
#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

namespace sorx::persistence {
namespace {
using Bytes = std::span<const std::byte>;
constexpr std::uint32_t magic = 0x53445031U;      // SDP1
constexpr std::uint32_t word_magic = 0x53575031U; // SWP1
constexpr std::uint32_t base_magic = 0x53425031U; // SBP1
constexpr std::uint32_t sbp2_magic = 0x53425032U; // SBP2
constexpr std::uint32_t srd2_magic = 0x53524432U; // SRD2
constexpr std::uint32_t sxrs_magic = 0x53585253U; // SXRS
constexpr std::uint64_t sfwdr3_magic = 0x335244574653ULL;
constexpr std::uint64_t sxrk_magic = 0x5358524bULL;

constexpr std::size_t base_header_size = 12U;
constexpr std::size_t header_size = 20U;
constexpr std::size_t sbp2_header_size = 56U;
constexpr std::size_t sbp2_footer_size = 4U;
constexpr std::size_t srd2_header_size = 26U;
constexpr std::size_t srd2_footer_size = 4U;
constexpr std::size_t maximum_image = 64U * 1024U * 1024U;
constexpr std::size_t anchor_size = 8U;

constexpr std::uint16_t kSectionHead = 1U << 0U;
constexpr std::uint16_t kSectionParents = 1U << 1U;
constexpr std::uint16_t kSectionArchived = 1U << 2U;
constexpr std::uint16_t kSectionCompleted = 1U << 3U;
constexpr std::uint16_t kSectionExecutions = 1U << 4U;
constexpr std::uint16_t kSectionAccountRisk = 1U << 5U;
constexpr std::uint16_t kAllSectionsMask =
    kSectionHead | kSectionParents | kSectionArchived |
    kSectionCompleted | kSectionExecutions | kSectionAccountRisk;

std::size_t bucket(Bytes bytes, std::size_t start, std::size_t slots) noexcept {
    auto block = support::get_be64(bytes.data() + start);
    if (bytes.size() - start >= 24) {
        block ^= support::get_be64(bytes.data() + start + 8) * 0x9e3779b97f4a7c15ULL;
        block ^= support::get_be64(bytes.data() + start + 16) * 0xbf58476d1ce4e5b9ULL;
    }
    block ^= block >> 33;
    block *= 0xff51afd7ed558ccdULL;
    return static_cast<std::size_t>(block >> 32) % slots;
}

struct Match {
    std::size_t offset{};
    std::size_t length{};
};

Match match_at(Bytes base, Bytes next, std::size_t offset, std::size_t position) noexcept {
    if (offset >= base.size()) return {};
    const auto limit = std::min(base.size() - offset, next.size() - position);
    if (limit < anchor_size || std::memcmp(base.data() + offset, next.data() + position, anchor_size) != 0)
        return {};
    const auto a = base.subspan(offset, limit);
    const auto b = next.subspan(position, limit);
    // Compare full chunks before scanning the short mismatching tail.
    std::size_t count = anchor_size;
    while (limit - count >= 64 && std::memcmp(a.data() + count, b.data() + count, 64) == 0) count += 64;
    while (count < limit && a[count] == b[count]) ++count;
    return {offset, count};
}

class PatchWriter {
public:
    explicit PatchWriter(std::vector<std::byte>& bytes) : out_(bytes) {}
    bool literal(Bytes bytes) noexcept {
        return bytes.empty() || (integer(static_cast<std::uint32_t>(bytes.size()) << 1) && append(bytes));
    }
    bool zeros(std::size_t count) noexcept { return integer((static_cast<std::uint32_t>(count) << 1) | 1U); }
    bool copy(Match match) noexcept {
        return integer((static_cast<std::uint32_t>(match.length) << 1) | 1U) &&
               integer(static_cast<std::uint32_t>(match.offset));
    }
private:
    bool append(Bytes bytes) noexcept {
        if (bytes.size() > out_.capacity() - out_.size()) return false;
        out_.insert(out_.end(), bytes.begin(), bytes.end());
        return true;
    }
    bool integer(std::uint32_t value) noexcept {
        std::array<std::byte, 5> word;
        std::size_t count{};
        do {
            const auto part = value & 0x7fU;
            value >>= 7;
            word[count++] = static_cast<std::byte>(part | (value ? 0x80U : 0U));
        } while (value);
        return append({word.data(), count});
    }
    std::vector<std::byte>& out_;
};

bool take_integer(Bytes& bytes, std::uint32_t& value) noexcept {
    value = 0;
    for (unsigned shift = 0; shift <= 28; shift += 7) {
        if (bytes.empty()) return false;
        const auto digit = std::to_integer<unsigned>(bytes.front());
        bytes = bytes.subspan(1);
        if (shift == 28 && digit > 15U) return false;
        value |= (digit & 0x7fU) << shift;
        if (!(digit & 0x80U)) return !shift || digit != 0; // canonical base-128
    }
    return false;
}

bool decode_body(Bytes base, Bytes instructions, std::size_t expected, std::vector<std::byte>* out) {
    std::size_t total{};
    while (!instructions.empty()) {
        std::uint32_t opcode{};
        if (!take_integer(instructions, opcode)) return false;
        const auto length = opcode >> 1;
        if (!length || length > expected - total) return false;
        Bytes part;
        if (opcode & 1U) {
            std::uint32_t offset{};
            if (!take_integer(instructions, offset) || offset > base.size() || length > base.size() - offset)
                return false;
            part = base.subspan(offset, length);
        } else {
            if (length > instructions.size()) return false;
            part = instructions.first(length);
            instructions = instructions.subspan(length);
        }
        total += length;
        if (out) out->insert(out->end(), part.begin(), part.end());
    }
    return total == expected;
}

bool begin_patch(Bytes base, Bytes next, std::vector<std::byte>& destination, std::uint32_t format) noexcept {
    destination.clear();
    if (base.size() > maximum_image || next.size() > maximum_image || destination.capacity() < header_size)
        return false;
    destination.resize(header_size);
    auto* header = destination.data();
    support::put_be32(header, format);
    support::put_be32(header + 4, static_cast<std::uint32_t>(base.size()));
    support::put_be32(header + 8, static_cast<std::uint32_t>(next.size()));
    support::put_be32(header + 12, support::crc32c(base));
    support::put_be32(header + 16, support::crc32c(next));
    return true;
}

bool decode_words(Bytes base, Bytes body, std::vector<std::byte>* decoded) {
    std::size_t minimum_offset{};
    while (!body.empty()) {
        if (body.size() < 4) return false;
        const auto offset = support::get_be32(body.data());
        if (offset >= base.size() || offset % 8 != 0 || offset < minimum_offset) return false;
        const auto length = std::min<std::size_t>(8, base.size() - offset);
        if (body.size() < 4 + length) return false;
        body = body.subspan(4);
        if (std::equal(body.begin(), body.begin() + length, base.begin() + offset)) return false;
        if (decoded) std::copy_n(body.begin(), length, decoded->begin() + offset);
        body = body.subspan(length);
        minimum_offset = offset + length;
    }
    return true;
}

bool unpack_base(Bytes body, std::size_t expected, std::vector<std::byte>* out) {
    if (out && expected > out->capacity() - out->size()) {
        // Reserve only on cold paths where caller did not pre-size capacity.
        out->reserve(out->size() + expected);
    }
    std::size_t total{};
    bool was_zero{}, last_literal_ends_zero{};
    while (!body.empty()) {
        std::uint32_t op{};
        if (!take_integer(body, op)) return false;
        const auto count = op >> 1;
        const bool zero = (op & 1U) != 0;
        if (!count || count > expected - total || (total && was_zero == zero)) return false;
        if (zero) {
            if (count < 2 || last_literal_ends_zero) return false;
            if (out) out->insert(out->end(), count, std::byte{});
        } else {
            if (count > body.size()) return false;
            const auto part = body.first(count);
            if (was_zero && part.front() == std::byte{}) return false;
            // Literal runs may include isolated zeros. Two consecutive zeros
            // belong to a maximal zero run and have a unique representation.
            bool previous_zero{};
            for (const auto b : part) {
                if (b == std::byte{} && previous_zero) return false;
                previous_zero = b == std::byte{};
            }
            last_literal_ends_zero = previous_zero;
            if (out) out->insert(out->end(), part.begin(), part.end());
            body = body.subspan(count);
        }
        total += count;
        was_zero = zero;
    }
    return total == expected;
}

bool unpack_base_noalloc(Bytes body, std::size_t expected, std::vector<std::byte>& out) noexcept {
    if (expected > out.capacity() - out.size()) return false;
    std::size_t total{};
    bool was_zero{}, last_literal_ends_zero{};
    while (!body.empty()) {
        std::uint32_t op{};
        if (!take_integer(body, op)) return false;
        const auto count = op >> 1;
        const bool zero = (op & 1U) != 0;
        if (!count || count > expected - total || (total && was_zero == zero)) return false;
        if (zero) {
            if (count < 2 || last_literal_ends_zero) return false;
            out.insert(out.end(), count, std::byte{});
        } else {
            if (count > body.size()) return false;
            const auto part = body.first(count);
            if (was_zero && part.front() == std::byte{}) return false;
            bool previous_zero{};
            for (const auto b : part) {
                if (b == std::byte{} && previous_zero) return false;
                previous_zero = b == std::byte{};
            }
            last_literal_ends_zero = previous_zero;
            out.insert(out.end(), part.begin(), part.end());
            body = body.subspan(count);
        }
        total += count;
        was_zero = zero;
    }
    return total == expected;
}

bool encode_zero_body(Bytes bytes, std::vector<std::byte>& destination) noexcept {
    destination.clear();
    if (bytes.size() > maximum_image) return false;
    PatchWriter output(destination);
    std::size_t literal_start{}, cursor{};
    while (cursor < bytes.size()) {
        if (bytes[cursor] != std::byte{}) {
            ++cursor;
            continue;
        }
        const auto run = cursor++;
        while (cursor + 8U <= bytes.size()) {
            std::uint64_t word = 0U;
            std::memcpy(&word, bytes.data() + cursor, sizeof(word));
            if (word != 0ULL) break;
            cursor += 8U;
        }
        while (cursor < bytes.size() && bytes[cursor] == std::byte{}) ++cursor;
        if (cursor - run < 2) continue;
        if (!output.literal(bytes.subspan(literal_start, run - literal_start)) || !output.zeros(cursor - run)) {
            destination.clear();
            return false;
        }
        literal_start = cursor;
    }
    if (output.literal(bytes.subspan(literal_start))) return true;
    destination.clear();
    return false;
}

bool append_raw_noalloc(std::vector<std::byte>& out, Bytes data) noexcept {
    if (data.size() > out.capacity() - out.size()) return false;
    out.insert(out.end(), data.begin(), data.end());
    return true;
}

bool append_u16_noalloc(std::vector<std::byte>& out, std::uint16_t v) noexcept {
    if (2U > out.capacity() - out.size()) return false;
    std::array<std::byte, 2U> buf{};
    support::put_be16(buf.data(), v);
    out.insert(out.end(), buf.begin(), buf.end());
    return true;
}

bool append_u32_noalloc(std::vector<std::byte>& out, std::uint32_t v) noexcept {
    if (4U > out.capacity() - out.size()) return false;
    std::array<std::byte, 4U> buf{};
    support::put_be32(buf.data(), v);
    out.insert(out.end(), buf.begin(), buf.end());
    return true;
}

bool append_u64_noalloc(std::vector<std::byte>& out, std::uint64_t v) noexcept {
    if (8U > out.capacity() - out.size()) return false;
    std::array<std::byte, 8U> buf{};
    support::put_be64(buf.data(), v);
    out.insert(out.end(), buf.begin(), buf.end());
    return true;
}

// Appends [u16 raw_len][u16 body_len][body_or_raw] into out without reallocating out.
bool pack_framed16_into(
    Bytes raw,
    std::vector<std::byte>& scratch,
    std::vector<std::byte>& out,
    std::uint16_t* framed_size_out = nullptr) noexcept {
    if (raw.empty() || raw.size() > std::numeric_limits<std::uint16_t>::max()) return false;
    const auto start = out.size();
    const bool compressed = encode_zero_body(raw, scratch) && !scratch.empty() && scratch.size() < raw.size();
    const Bytes payload = compressed ? Bytes{scratch} : raw;
    const auto body_len = compressed ? static_cast<std::uint16_t>(scratch.size()) : std::uint16_t{0U};
    if (4U + payload.size() > out.capacity() - out.size()) return false;
    if (!append_u16_noalloc(out, static_cast<std::uint16_t>(raw.size())) ||
        !append_u16_noalloc(out, body_len) ||
        !append_raw_noalloc(out, payload)) {
        out.resize(start);
        return false;
    }
    const std::size_t written = out.size() - start;
    if (written > std::numeric_limits<std::uint16_t>::max()) {
        out.resize(start);
        return false;
    }
    if (framed_size_out) *framed_size_out = static_cast<std::uint16_t>(written);
    return true;
}

// Cold-path framed16 builder (reserves scratch/out as needed during startup seeding).
bool pack_framed16_cold(Bytes raw, std::vector<std::byte>& scratch, std::vector<std::byte>& out) {
    if (raw.empty() || raw.size() > std::numeric_limits<std::uint16_t>::max()) return false;
    if (scratch.capacity() < raw.size() + 16U) scratch.reserve(raw.size() + 16U);
    if (out.capacity() - out.size() < 4U + raw.size()) out.reserve(out.size() + 4U + raw.size());
    return pack_framed16_into(raw, scratch, out);
}

// Appends [u32 raw_len][u32 body_len][body_or_raw] into out without reallocating out.
bool pack_framed32_into(
    Bytes raw,
    std::vector<std::byte>& scratch,
    std::vector<std::byte>& out) noexcept {
    if (raw.empty() || raw.size() > maximum_image) return false;
    const auto start = out.size();
    const bool compressed = encode_zero_body(raw, scratch) && !scratch.empty() && scratch.size() < raw.size();
    const Bytes payload = compressed ? Bytes{scratch} : raw;
    const auto body_len = compressed ? static_cast<std::uint32_t>(scratch.size()) : std::uint32_t{0U};
    if (8U + payload.size() > out.capacity() - out.size()) return false;
    if (!append_u32_noalloc(out, static_cast<std::uint32_t>(raw.size())) ||
        !append_u32_noalloc(out, body_len) ||
        !append_raw_noalloc(out, payload)) {
        out.resize(start);
        return false;
    }
    return true;
}

bool pack_framed32_cold(Bytes raw, std::vector<std::byte>& scratch, std::vector<std::byte>& out) {
    if (raw.empty() || raw.size() > maximum_image) return false;
    if (scratch.capacity() < raw.size() + 32U) scratch.reserve(raw.size() + 32U);
    if (out.capacity() - out.size() < 8U + raw.size()) out.reserve(out.size() + 8U + raw.size());
    return pack_framed32_into(raw, scratch, out);
}

bool consume_framed16_validate(
    Bytes& cursor,
    std::uint16_t& raw_len_out,
    Bytes& framed_out,
    std::vector<std::byte>* unpack_out) {
    if (cursor.size() < 4U) return false;
    const std::uint16_t raw_len = support::get_be16(cursor.data());
    const std::uint16_t body_len = support::get_be16(cursor.data() + 2U);
    if (raw_len == 0U || (body_len != 0U && body_len >= raw_len)) return false;
    const std::size_t payload_len = body_len == 0U ? raw_len : body_len;
    if (cursor.size() - 4U < payload_len) return false;
    const Bytes body = cursor.subspan(4U, payload_len);
    if (body_len == 0U) {
        if (unpack_out) unpack_out->insert(unpack_out->end(), body.begin(), body.end());
    } else {
        if (!unpack_base(body, raw_len, unpack_out)) return false;
    }
    raw_len_out = raw_len;
    framed_out = cursor.first(4U + payload_len);
    cursor = cursor.subspan(4U + payload_len);
    return true;
}

bool unpack_framed16_noalloc(Bytes& cursor, std::vector<std::byte>& out) noexcept {
    if (cursor.size() < 4U) return false;
    const std::uint16_t raw_len = support::get_be16(cursor.data());
    const std::uint16_t body_len = support::get_be16(cursor.data() + 2U);
    if (raw_len == 0U || (body_len != 0U && body_len >= raw_len)) return false;
    const std::size_t payload_len = body_len == 0U ? raw_len : body_len;
    if (cursor.size() - 4U < payload_len) return false;
    const Bytes body = cursor.subspan(4U, payload_len);
    if (body_len == 0U) {
        if (!append_raw_noalloc(out, body)) return false;
    } else {
        if (!unpack_base_noalloc(body, raw_len, out)) return false;
    }
    cursor = cursor.subspan(4U + payload_len);
    return true;
}

bool consume_framed32_validate(
    Bytes& cursor,
    std::uint32_t& raw_len_out,
    Bytes& framed_out,
    std::vector<std::byte>* unpack_out) {
    if (cursor.size() < 8U) return false;
    const std::uint32_t raw_len = support::get_be32(cursor.data());
    const std::uint32_t body_len = support::get_be32(cursor.data() + 4U);
    if (raw_len == 0U || raw_len > maximum_image || (body_len != 0U && body_len >= raw_len)) return false;
    const std::size_t payload_len = body_len == 0U ? raw_len : body_len;
    if (cursor.size() - 8U < payload_len) return false;
    const Bytes body = cursor.subspan(8U, payload_len);
    if (body_len == 0U) {
        if (unpack_out) unpack_out->insert(unpack_out->end(), body.begin(), body.end());
    } else {
        if (!unpack_base(body, raw_len, unpack_out)) return false;
    }
    raw_len_out = raw_len;
    framed_out = cursor.first(8U + payload_len);
    cursor = cursor.subspan(8U + payload_len);
    return true;
}

bool unpack_framed32_noalloc(Bytes framed, std::vector<std::byte>& out) noexcept {
    if (framed.size() < 8U) return false;
    const std::uint32_t raw_len = support::get_be32(framed.data());
    const std::uint32_t body_len = support::get_be32(framed.data() + 4U);
    if (raw_len == 0U || raw_len > maximum_image || (body_len != 0U && body_len >= raw_len)) return false;
    const std::size_t payload_len = body_len == 0U ? raw_len : body_len;
    if (framed.size() != 8U + payload_len) return false;
    const Bytes body = framed.subspan(8U, payload_len);
    return body_len == 0U ? append_raw_noalloc(out, body) : unpack_base_noalloc(body, raw_len, out);
}

struct ParsedSlotSlice final {
    std::uint32_t slot{};
    Bytes raw;
};

struct ParsedSxrsView final {
    std::uint16_t runtime_version{};
    std::uint32_t prefix_len{};
    Bytes prefix;
    Bytes active_core_head;
    std::uint32_t parent_capacity{};
    std::vector<ParsedSlotSlice> parents;
    std::vector<Bytes> archived;
    std::vector<Bytes> completed;
    std::uint32_t exec_table_capacity{};
    std::vector<ParsedSlotSlice> executions;
    Bytes account_risk;
};

class Cursor final {
public:
    explicit Cursor(Bytes data) noexcept : data_(data) {}

    [[nodiscard]] bool skip(std::size_t n) noexcept {
        if (n > data_.size() - pos_) return false;
        pos_ += n;
        return true;
    }
    [[nodiscard]] bool u16(std::uint16_t& v) noexcept {
        if (2U > data_.size() - pos_) return false;
        v = support::get_be16(data_.data() + pos_);
        pos_ += 2U;
        return true;
    }
    [[nodiscard]] bool u32(std::uint32_t& v) noexcept {
        if (4U > data_.size() - pos_) return false;
        v = support::get_be32(data_.data() + pos_);
        pos_ += 4U;
        return true;
    }
    [[nodiscard]] bool u64(std::uint64_t& v) noexcept {
        if (8U > data_.size() - pos_) return false;
        v = support::get_be64(data_.data() + pos_);
        pos_ += 8U;
        return true;
    }
    [[nodiscard]] std::size_t pos() const noexcept { return pos_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - pos_; }
    [[nodiscard]] Bytes slice(std::size_t start, std::size_t end) const noexcept {
        return data_.subspan(start, end - start);
    }

private:
    Bytes data_;
    std::size_t pos_{};
};

bool skip_live_parent(Cursor& c) noexcept {
    if (!c.skip(17U * 8U)) return false;
    std::uint64_t has_pending{};
    if (!c.u64(has_pending) || has_pending > 1ULL) return false;
    return has_pending == 0ULL || c.skip(3U * 8U);
}

bool skip_child_common(Cursor& c, bool require_nonzero_wire) noexcept {
    if (!c.skip(8U * 8U)) return false;
    std::uint64_t wire_len{};
    if (!c.u64(wire_len) || wire_len > 128ULL || (require_nonzero_wire && wire_len == 0ULL) || !c.skip(static_cast<std::size_t>(wire_len)))
        return false;
    std::uint64_t cancel_len{};
    if (!c.u64(cancel_len) || cancel_len > 128ULL || !c.skip(static_cast<std::size_t>(cancel_len)))
        return false;
    return c.skip(18U * 8U);
}

BaseLoadStatus parse_sxrs_view(
    Bytes sxrs,
    const std::uint16_t expected_runtime_version,
    ParsedSxrsView& out) {
    if (sxrs.size() < 6U || sxrs.size() > maximum_image) {
        return BaseLoadStatus::Corrupt;
    }
    Cursor c(sxrs);
    std::uint32_t top_magic{};
    std::uint16_t top_version{};
    if (!c.u32(top_magic) || !c.u16(top_version)) return BaseLoadStatus::Corrupt;
    if (top_magic != sxrs_magic ||
        (expected_runtime_version != 0U && top_version != expected_runtime_version)) {
        return BaseLoadStatus::IncompatibleVersion;
    }
    out = {};
    out.runtime_version = top_version;

    std::uint64_t rib_rev{}, cand_gen{};
    std::uint32_t admin_venues{};
    if (!c.u64(rib_rev) || !c.u64(cand_gen) || rib_rev == 0ULL || cand_gen == 0ULL ||
        !c.u32(admin_venues) || admin_venues > c.remaining() / 5U || !c.skip(static_cast<std::size_t>(admin_venues) * 5U)) {
        return BaseLoadStatus::Corrupt;
    }
    const std::size_t prefix_len = c.pos();
    if (prefix_len > std::numeric_limits<std::uint32_t>::max()) return BaseLoadStatus::Corrupt;
    out.prefix_len = static_cast<std::uint32_t>(prefix_len);
    out.prefix = c.slice(0U, prefix_len);

    std::uint32_t core_len{};
    if (!c.u32(core_len) || core_len != c.remaining()) {
        return BaseLoadStatus::Corrupt;
    }
    const std::size_t core_head_start = c.pos();

    // Forwarder prefix ("SFWDR3")
    std::uint64_t fwdr_magic{};
    if (!c.u64(fwdr_magic) || fwdr_magic != sfwdr3_magic) {
        return BaseLoadStatus::IncompatibleVersion;
    }
    if (!c.skip(3U * 8U)) return BaseLoadStatus::Corrupt;
    std::uint64_t conn_count{};
    if (!c.u64(conn_count) || conn_count > c.remaining() / 32U || !c.skip(static_cast<std::size_t>(conn_count) * 32U)) {
        return BaseLoadStatus::Corrupt;
    }
    std::uint64_t ctrl_len{};
    if (!c.u64(ctrl_len) || ctrl_len > c.remaining() || !c.skip(static_cast<std::size_t>(ctrl_len))) {
        return BaseLoadStatus::Corrupt;
    }
    std::uint64_t inst_count{};
    if (!c.u64(inst_count)) return BaseLoadStatus::Corrupt;
    for (std::uint64_t i = 0; i < inst_count; ++i) {
        std::uint64_t slot_count{};
        if (!c.skip(8U) || !c.u64(slot_count) || slot_count > 8ULL ||
            slot_count > c.remaining() / 24U || !c.skip(static_cast<std::size_t>(slot_count) * 24U)) {
            return BaseLoadStatus::Corrupt;
        }
    }

    // RouteKernel active header ("SXRK" v2)
    std::uint64_t rk_magic{}, rk_version{};
    if (!c.u64(rk_magic) || !c.u64(rk_version)) return BaseLoadStatus::Corrupt;
    if (rk_magic != sxrk_magic || rk_version != 2ULL) {
        return BaseLoadStatus::IncompatibleVersion;
    }
    if (!c.skip(9U * 8U)) return BaseLoadStatus::Corrupt;
    std::uint64_t rk_venues{};
    if (!c.u64(rk_venues) || rk_venues > c.remaining() / 72U || !c.skip(static_cast<std::size_t>(rk_venues) * 72U)) {
        return BaseLoadStatus::Corrupt;
    }
    out.active_core_head = c.slice(core_head_start, c.pos());

    // Section 2: Parents sparse slots
    std::uint64_t parent_cap{}, non_empty_parents{};
    if (!c.u64(parent_cap) || !c.u64(non_empty_parents) ||
        parent_cap == 0ULL || parent_cap > 4096ULL || non_empty_parents > parent_cap) {
        return BaseLoadStatus::Corrupt;
    }
    out.parent_capacity = static_cast<std::uint32_t>(parent_cap);
    out.parents.reserve(static_cast<std::size_t>(non_empty_parents));
    std::uint64_t next_parent_slot = 0ULL;
    for (std::uint64_t i = 0; i < non_empty_parents; ++i) {
        const std::size_t entry_start = c.pos();
        std::uint64_t slot_idx{}, row_state{};
        if (!c.u64(slot_idx) || !c.u64(row_state) ||
            slot_idx < next_parent_slot || slot_idx >= parent_cap ||
            (row_state != 1ULL && row_state != 2ULL)) {
            return BaseLoadStatus::Corrupt;
        }
        next_parent_slot = slot_idx + 1ULL;
        if (row_state == 1ULL) {
            std::uint64_t child_count{};
            if (!c.skip(16U) || !c.u64(child_count) || child_count > 8ULL ||
                !c.skip(8U) || !skip_live_parent(c)) {
                return BaseLoadStatus::Corrupt;
            }
            for (std::uint64_t ch = 0; ch < child_count; ++ch) {
                if (!skip_child_common(c, true) || !c.skip(20U * 8U)) {
                    return BaseLoadStatus::Corrupt;
                }
            }
        }
        out.parents.push_back(ParsedSlotSlice{
            static_cast<std::uint32_t>(slot_idx),
            c.slice(entry_start, c.pos()),
        });
    }

    // Section 3: Archived children
    std::uint64_t archived_count{};
    if (!c.u64(archived_count) || archived_count > std::numeric_limits<std::uint32_t>::max()) {
        return BaseLoadStatus::Corrupt;
    }
    out.archived.reserve(static_cast<std::size_t>(archived_count));
    for (std::uint64_t i = 0; i < archived_count; ++i) {
        const std::size_t child_start = c.pos();
        if (!skip_child_common(c, true)) return BaseLoadStatus::Corrupt;
        out.archived.push_back(c.slice(child_start, c.pos()));
    }

    // Section 4: Completed parents
    std::uint64_t completed_count{};
    if (!c.u64(completed_count) || completed_count > std::numeric_limits<std::uint32_t>::max()) {
        return BaseLoadStatus::Corrupt;
    }
    out.completed.reserve(static_cast<std::size_t>(completed_count));
    for (std::uint64_t i = 0; i < completed_count; ++i) {
        const std::size_t par_start = c.pos();
        if (!skip_live_parent(c)) return BaseLoadStatus::Corrupt;
        out.completed.push_back(c.slice(par_start, c.pos()));
    }

    // Section 5: Executions sparse slots
    std::uint64_t exec_cap{}, occupied_execs{};
    if (!c.u64(exec_cap) || !c.u64(occupied_execs) ||
        exec_cap == 0ULL || exec_cap > std::numeric_limits<std::uint32_t>::max() ||
        occupied_execs > exec_cap) {
        return BaseLoadStatus::Corrupt;
    }
    out.exec_table_capacity = static_cast<std::uint32_t>(exec_cap);
    out.executions.reserve(static_cast<std::size_t>(occupied_execs));
    std::uint64_t next_exec_slot = 0ULL;
    for (std::uint64_t i = 0; i < occupied_execs; ++i) {
        const std::size_t exec_start = c.pos();
        std::uint64_t slot_idx{}, id_size{};
        if (!c.u64(slot_idx) || slot_idx < next_exec_slot || slot_idx >= exec_cap ||
            !c.skip(16U) || !c.u64(id_size) || id_size == 0ULL || id_size > 128ULL ||
            !c.skip(static_cast<std::size_t>(id_size)) || !c.skip(7U * 8U)) {
            return BaseLoadStatus::Corrupt;
        }
        next_exec_slot = slot_idx + 1ULL;
        out.executions.push_back(ParsedSlotSlice{
            static_cast<std::uint32_t>(slot_idx),
            c.slice(exec_start, c.pos()),
        });
    }

    // Section 6: Account risk tail
    const std::size_t risk_start = c.pos();
    std::uint64_t has_risk{};
    if (!c.u64(has_risk) || has_risk > 1ULL) return BaseLoadStatus::Corrupt;
    if (has_risk == 1ULL) {
        std::uint64_t acc_c{}, cli_c{}, par_c{}, req_c{};
        if (!c.skip(6U * 8U) || !c.u64(acc_c) || !c.u64(cli_c) ||
            !c.u64(par_c) || !c.u64(req_c)) {
            return BaseLoadStatus::Corrupt;
        }
        const std::uint64_t max_words = c.remaining() / 8U;
        if (acc_c > max_words / 4U || cli_c > max_words / 9U ||
            par_c > max_words / 7U || req_c > max_words / 6U) {
            return BaseLoadStatus::Corrupt;
        }
        const std::uint64_t words = acc_c * 4ULL + cli_c * 9ULL + par_c * 7ULL + req_c * 6ULL;
        if (words > max_words || !c.skip(static_cast<std::size_t>(words) * 8U)) {
            return BaseLoadStatus::Corrupt;
        }
    }
    if (c.remaining() != 0U) return BaseLoadStatus::Corrupt;
    out.account_risk = c.slice(risk_start, c.pos());
    return BaseLoadStatus::Ok;
}

} // namespace

bool StateDeltaEncoder::encode_base(Bytes bytes, std::vector<std::byte>& destination) noexcept {
    destination.clear();
    if (bytes.size() > maximum_image || destination.capacity() < base_header_size) return false;
    destination.resize(base_header_size);
    support::put_be32(destination.data(), base_magic);
    support::put_be32(destination.data() + 4, static_cast<std::uint32_t>(bytes.size()));
    support::put_be32(destination.data() + 8, support::crc32c(bytes));
    PatchWriter output(destination);
    std::size_t literal_start{}, cursor{};
    while (cursor < bytes.size()) {
        if (bytes[cursor] != std::byte{}) { ++cursor; continue; }
        const auto run = cursor++;
        while (cursor < bytes.size() && bytes[cursor] == std::byte{}) ++cursor;
        if (cursor - run < 2) continue;
        if (!output.literal(bytes.subspan(literal_start, run - literal_start)) || !output.zeros(cursor - run)) {
            destination.clear();
            return false;
        }
        literal_start = cursor;
    }
    if (output.literal(bytes.subspan(literal_start))) return true;
    destination.clear();
    return false;
}

bool decode_state_base(Bytes packed, std::vector<std::byte>& result) {
    if (packed.size() >= sbp2_header_size + sbp2_footer_size &&
        support::get_be32(packed.data()) == sbp2_magic) {
        SegmentedRuntimeImage segmented;
        if (segmented.load_packed_base(packed, 0U) != BaseLoadStatus::Ok) {
            return false;
        }
        std::vector<std::byte> materialized;
        if (!segmented.materialize_sxrs(materialized)) return false;
        result.swap(materialized);
        return true;
    }
    if (packed.size() < base_header_size || support::get_be32(packed.data()) != base_magic) return false;
    const auto expected = support::get_be32(packed.data() + 4);
    const auto body = packed.subspan(base_header_size);
    if (expected > maximum_image || !unpack_base(body, expected, nullptr)) return false;
    std::vector<std::byte> decoded;
    decoded.reserve(expected);
    if (!unpack_base(body, expected, &decoded) ||
        support::crc32c(decoded) != support::get_be32(packed.data() + 8)) return false;
    result.swap(decoded);
    return true;
}

bool StateDeltaEncoder::encode_words(Bytes base, Bytes next, std::vector<std::byte>& destination) noexcept {
    if (base.size() != next.size()) { destination.clear(); return false; }
    if (!begin_patch(base, next, destination, word_magic)) return false;
    for (std::size_t offset = 0; offset < next.size(); offset += 8) {
        const auto length = std::min<std::size_t>(8, next.size() - offset);
        if (std::memcmp(base.data() + offset, next.data() + offset, length) == 0) continue;
        if (4 + length > destination.capacity() - destination.size()) {
            destination.clear();
            return false;
        }
        const auto start = destination.size();
        destination.resize(start + 4 + length);
        support::put_be32(destination.data() + start, static_cast<std::uint32_t>(offset));
        std::memcpy(destination.data() + start + 4, next.data() + offset, length);
    }
    return true;
}

bool StateDeltaEncoder::encode(Bytes base, Bytes next, std::vector<std::byte>& destination) noexcept {
    if (!begin_patch(base, next, destination, magic)) return false;
    anchors_.fill(0);
    const auto stride = std::max(anchor_size, (base.size() + anchors_.size() - 1) / anchors_.size());
    for (std::size_t i = 0; i + anchor_size <= base.size(); i += stride)
        anchors_[bucket(base, i, anchors_.size())] = static_cast<std::uint32_t>(i + 1);

    PatchWriter output(destination);
    std::size_t position{}, literals{}, previous_end{};
    while (anchor_size <= next.size() - position) {
        const auto pending = position - literals;
        const auto expected = previous_end + pending;
        // The last matching run predicts most sparse changes without a lookup.
        auto match = match_at(base, next, expected, position);
        if (match.length < 64) {
            auto consider = [&](std::size_t offset) {
                auto candidate = match_at(base, next, offset, position);
                if (candidate.length > match.length) match = candidate;
            };
            // Anchor both endpoints. These handle an insertion/deletion of any
            // size even when an otherwise unchanged suffix has moved.
            if (pending) consider(previous_end);
            if (position != expected) consider(position);
            if (base.size() + position >= next.size()) consider(base.size() + position - next.size());
            const auto anchor = anchors_[bucket(next, position, anchors_.size())];
            if (anchor) consider(anchor - 1U);
            if (match.length < 64 && pending < 64U) {
                // Capture small neighboring field shifts between sparse samples.
                for (std::size_t delta = 1; delta <= 32 && match.length < 64; ++delta) {
                    if (expected >= delta) consider(expected - delta);
                    if (match.length < 64) consider(expected + delta);
                }
            }
        }
        if (!match.length) { ++position; continue; }
        if (!output.literal(next.subspan(literals, pending)) || !output.copy(match)) {
            destination.clear();
            return false;
        }
        previous_end = match.offset + match.length;
        position += match.length;
        literals = position;
    }
    if (output.literal(next.subspan(literals))) return true;
    destination.clear();
    return false;
}

bool apply_state_delta(Bytes base, Bytes patch, std::vector<std::byte>& result) {
    if (patch.size() >= srd2_header_size + srd2_footer_size &&
        support::get_be32(patch.data()) == srd2_magic) {
        SegmentedRuntimeImage segmented;
        if (segmented.load_raw_sxrs(base, 0U) != BaseLoadStatus::Ok ||
            !segmented.apply_delta(patch, 0U)) {
            return false;
        }
        std::vector<std::byte> materialized;
        if (!segmented.materialize_sxrs(materialized)) return false;
        result.swap(materialized);
        return true;
    }
    if (patch.size() < header_size ||
        base.size() > maximum_image || support::get_be32(patch.data() + 4) != base.size() ||
        support::get_be32(patch.data() + 12) != support::crc32c(base)) return false;
    const auto expected = support::get_be32(patch.data() + 8);
    const auto target_crc = support::get_be32(patch.data() + 16);
    const auto body = patch.subspan(header_size);
    if (expected > maximum_image) return false;
    const auto format = support::get_be32(patch.data());
    std::vector<std::byte> decoded;
    if (format == word_magic) {
        if (expected != base.size() || !decode_words(base, body, nullptr)) return false;
        decoded.assign(base.begin(), base.end());
        if (!decode_words(base, body, &decoded)) return false;
    } else if (format == magic) {
        if (!decode_body(base, body, expected, nullptr)) return false;
        decoded.reserve(expected);
        if (!decode_body(base, body, expected, &decoded)) return false;
    } else return false;
    if (decoded.size() != expected || support::crc32c(decoded) != target_crc) return false;
    result.swap(decoded);
    return true;
}

void SegmentedRuntimeImage::clear() noexcept {
    has_base_ = false;
    runtime_version_ = 0U;
    prefix_len_ = 0U;
    head_.clear();
    parent_capacity_ = 0U;
    non_empty_parents_ = 0U;
    parent_slots_.clear();
    archived_count_ = 0U;
    archived_packed_stream_.clear();
    completed_count_ = 0U;
    completed_packed_stream_.clear();
    exec_table_capacity_ = 0U;
    occupied_execs_ = 0U;
    exec_slots_.clear();
    account_risk_raw_size_ = 0U;
    account_risk_framed_.clear();
}

BaseLoadStatus SegmentedRuntimeImage::load_raw_sxrs(
    const Bytes sxrs_bytes,
    const std::uint16_t expected_runtime_version) {
    ParsedSxrsView parsed;
    const BaseLoadStatus status = parse_sxrs_view(sxrs_bytes, expected_runtime_version, parsed);
    if (status != BaseLoadStatus::Ok) return status;

    SegmentedRuntimeImage staged;
    staged.runtime_version_ = parsed.runtime_version;
    staged.prefix_len_ = parsed.prefix_len;
    staged.head_.reserve(parsed.prefix.size() + 4U + parsed.active_core_head.size());
    staged.head_.insert(staged.head_.end(), parsed.prefix.begin(), parsed.prefix.end());
    staged.head_.insert(staged.head_.end(), 4U, std::byte{});
    staged.head_.insert(
        staged.head_.end(),
        parsed.active_core_head.begin(),
        parsed.active_core_head.end());

    std::vector<std::byte> scratch;
    staged.parent_capacity_ = parsed.parent_capacity;
    staged.parent_slots_.resize(parsed.parent_capacity);
    staged.non_empty_parents_ = static_cast<std::uint32_t>(parsed.parents.size());
    for (const auto& entry : parsed.parents) {
        auto& dst = staged.parent_slots_[entry.slot];
        dst.raw_size = static_cast<std::uint32_t>(entry.raw.size());
        if (!pack_framed16_cold(entry.raw, scratch, dst.framed)) {
            return BaseLoadStatus::Corrupt;
        }
    }

    staged.archived_count_ = static_cast<std::uint32_t>(parsed.archived.size());
    for (const auto& raw_child : parsed.archived) {
        if (!pack_framed16_cold(raw_child, scratch, staged.archived_packed_stream_)) {
            return BaseLoadStatus::Corrupt;
        }
    }

    staged.completed_count_ = static_cast<std::uint32_t>(parsed.completed.size());
    for (const auto& raw_parent : parsed.completed) {
        if (!pack_framed16_cold(raw_parent, scratch, staged.completed_packed_stream_)) {
            return BaseLoadStatus::Corrupt;
        }
    }

    staged.exec_table_capacity_ = parsed.exec_table_capacity;
    staged.exec_slots_.resize(parsed.exec_table_capacity);
    staged.occupied_execs_ = static_cast<std::uint32_t>(parsed.executions.size());
    for (const auto& entry : parsed.executions) {
        auto& dst = staged.exec_slots_[entry.slot];
        dst.raw_size = static_cast<std::uint32_t>(entry.raw.size());
        if (!pack_framed16_cold(entry.raw, scratch, dst.framed)) {
            return BaseLoadStatus::Corrupt;
        }
    }

    staged.account_risk_raw_size_ = static_cast<std::uint32_t>(parsed.account_risk.size());
    if (!pack_framed32_cold(parsed.account_risk, scratch, staged.account_risk_framed_)) {
        return BaseLoadStatus::Corrupt;
    }

    staged.has_base_ = true;
    *this = std::move(staged);
    return BaseLoadStatus::Ok;
}

BaseLoadStatus SegmentedRuntimeImage::load_packed_base(
    const Bytes packed_bytes,
    const std::uint16_t expected_runtime_version) {
    if (packed_bytes.size() < 4U) return BaseLoadStatus::Corrupt;
    const std::uint32_t fmt = support::get_be32(packed_bytes.data());
    if (fmt == base_magic) {
        std::vector<std::byte> raw;
        if (!decode_state_base(packed_bytes, raw)) return BaseLoadStatus::Corrupt;
        return load_raw_sxrs(raw, expected_runtime_version);
    }
    if (fmt != sbp2_magic || packed_bytes.size() < sbp2_header_size + sbp2_footer_size) {
        return BaseLoadStatus::Corrupt;
    }
    const std::size_t crc_offset = packed_bytes.size() - sbp2_footer_size;
    if (support::crc32c(packed_bytes.first(crc_offset)) !=
        support::get_be32(packed_bytes.data() + crc_offset)) {
        return BaseLoadStatus::Corrupt;
    }

    const std::uint32_t prefix_len = support::get_be32(packed_bytes.data() + 4U);
    const std::uint32_t head_bytes_len = support::get_be32(packed_bytes.data() + 8U);
    const std::uint32_t parent_cap = support::get_be32(packed_bytes.data() + 12U);
    const std::uint32_t non_empty_parents = support::get_be32(packed_bytes.data() + 16U);
    const std::uint32_t parent_sec_len = support::get_be32(packed_bytes.data() + 20U);
    const std::uint32_t archived_count = support::get_be32(packed_bytes.data() + 24U);
    const std::uint32_t archived_sec_len = support::get_be32(packed_bytes.data() + 28U);
    const std::uint32_t completed_count = support::get_be32(packed_bytes.data() + 32U);
    const std::uint32_t completed_sec_len = support::get_be32(packed_bytes.data() + 36U);
    const std::uint32_t exec_cap = support::get_be32(packed_bytes.data() + 40U);
    const std::uint32_t occupied_execs = support::get_be32(packed_bytes.data() + 44U);
    const std::uint32_t exec_sec_len = support::get_be32(packed_bytes.data() + 48U);
    const std::uint32_t risk_sec_len = support::get_be32(packed_bytes.data() + 52U);

    if (parent_cap == 0U || parent_cap > 4096U || non_empty_parents > parent_cap ||
        exec_cap == 0U || occupied_execs > exec_cap) {
        return BaseLoadStatus::Corrupt;
    }
    const std::uint64_t expected_body =
        static_cast<std::uint64_t>(head_bytes_len) + parent_sec_len + archived_sec_len +
        completed_sec_len + exec_sec_len + risk_sec_len;
    if (expected_body != crc_offset - sbp2_header_size) {
        return BaseLoadStatus::Corrupt;
    }

    Bytes body = packed_bytes.subspan(sbp2_header_size, crc_offset - sbp2_header_size);
    SegmentedRuntimeImage staged;
    staged.prefix_len_ = prefix_len;

    // 1. Head
    Bytes head_cursor = body.first(head_bytes_len);
    body = body.subspan(head_bytes_len);
    std::uint32_t head_raw_len{};
    Bytes head_framed{};
    if (!consume_framed32_validate(head_cursor, head_raw_len, head_framed, &staged.head_) ||
        !head_cursor.empty() || staged.head_.size() < 6U ||
        prefix_len + 4U > staged.head_.size()) {
        return BaseLoadStatus::Corrupt;
    }
    for (std::size_t z = 0; z < 4U; ++z) {
        if (staged.head_[prefix_len + z] != std::byte{}) return BaseLoadStatus::Corrupt;
    }
    const std::uint32_t top_magic = support::get_be32(staged.head_.data());
    const std::uint16_t top_ver = support::get_be16(staged.head_.data() + 4U);
    if (top_magic != sxrs_magic ||
        (expected_runtime_version != 0U && top_ver != expected_runtime_version)) {
        return BaseLoadStatus::IncompatibleVersion;
    }
    staged.runtime_version_ = top_ver;

    // 2. Parents
    Bytes parent_cursor = body.first(parent_sec_len);
    body = body.subspan(parent_sec_len);
    staged.parent_capacity_ = parent_cap;
    staged.non_empty_parents_ = non_empty_parents;
    staged.parent_slots_.resize(parent_cap);
    std::vector<std::byte> slot_raw;
    std::uint64_t next_parent_slot = 0ULL;
    for (std::uint32_t i = 0; i < non_empty_parents; ++i) {
        slot_raw.clear();
        std::uint16_t raw_len{};
        Bytes framed{};
        if (!consume_framed16_validate(parent_cursor, raw_len, framed, &slot_raw) ||
            slot_raw.size() < 16U) {
            return BaseLoadStatus::Corrupt;
        }
        const std::uint64_t slot_idx = support::get_be64(slot_raw.data());
        if (slot_idx < next_parent_slot || slot_idx >= parent_cap) {
            return BaseLoadStatus::Corrupt;
        }
        next_parent_slot = slot_idx + 1ULL;
        auto& dst = staged.parent_slots_[static_cast<std::size_t>(slot_idx)];
        dst.raw_size = raw_len;
        dst.framed.assign(framed.begin(), framed.end());
    }
    if (!parent_cursor.empty()) return BaseLoadStatus::Corrupt;

    // 3. Archived
    Bytes arch_cursor = body.first(archived_sec_len);
    body = body.subspan(archived_sec_len);
    staged.archived_count_ = archived_count;
    staged.archived_packed_stream_.assign(arch_cursor.begin(), arch_cursor.end());
    for (std::uint32_t i = 0; i < archived_count; ++i) {
        std::uint16_t raw_len{};
        Bytes framed{};
        if (!consume_framed16_validate(arch_cursor, raw_len, framed, nullptr)) {
            return BaseLoadStatus::Corrupt;
        }
    }
    if (!arch_cursor.empty()) return BaseLoadStatus::Corrupt;

    // 4. Completed
    Bytes comp_cursor = body.first(completed_sec_len);
    body = body.subspan(completed_sec_len);
    staged.completed_count_ = completed_count;
    staged.completed_packed_stream_.assign(comp_cursor.begin(), comp_cursor.end());
    for (std::uint32_t i = 0; i < completed_count; ++i) {
        std::uint16_t raw_len{};
        Bytes framed{};
        if (!consume_framed16_validate(comp_cursor, raw_len, framed, nullptr)) {
            return BaseLoadStatus::Corrupt;
        }
    }
    if (!comp_cursor.empty()) return BaseLoadStatus::Corrupt;

    // 5. Executions
    Bytes exec_cursor = body.first(exec_sec_len);
    body = body.subspan(exec_sec_len);
    staged.exec_table_capacity_ = exec_cap;
    staged.occupied_execs_ = occupied_execs;
    staged.exec_slots_.resize(exec_cap);
    std::uint64_t next_exec_slot = 0ULL;
    for (std::uint32_t i = 0; i < occupied_execs; ++i) {
        slot_raw.clear();
        std::uint16_t raw_len{};
        Bytes framed{};
        if (!consume_framed16_validate(exec_cursor, raw_len, framed, &slot_raw) ||
            slot_raw.size() < 32U) {
            return BaseLoadStatus::Corrupt;
        }
        const std::uint64_t slot_idx = support::get_be64(slot_raw.data());
        if (slot_idx < next_exec_slot || slot_idx >= exec_cap) {
            return BaseLoadStatus::Corrupt;
        }
        next_exec_slot = slot_idx + 1ULL;
        auto& dst = staged.exec_slots_[static_cast<std::size_t>(slot_idx)];
        dst.raw_size = raw_len;
        dst.framed.assign(framed.begin(), framed.end());
    }
    if (!exec_cursor.empty()) return BaseLoadStatus::Corrupt;

    // 6. Account risk
    Bytes risk_cursor = body.first(risk_sec_len);
    body = body.subspan(risk_sec_len);
    std::uint32_t risk_raw_len{};
    Bytes risk_framed{};
    if (!consume_framed32_validate(risk_cursor, risk_raw_len, risk_framed, nullptr) ||
        !risk_cursor.empty() || !body.empty()) {
        return BaseLoadStatus::Corrupt;
    }
    staged.account_risk_raw_size_ = risk_raw_len;
    staged.account_risk_framed_.assign(risk_framed.begin(), risk_framed.end());

    // Final structural check over materialized SXRS view on base load
    std::vector<std::byte> check_sxrs;
    staged.has_base_ = true;
    if (!staged.materialize_sxrs(check_sxrs)) return BaseLoadStatus::Corrupt;
    ParsedSxrsView verified;
    const auto verify_status = parse_sxrs_view(check_sxrs, expected_runtime_version, verified);
    if (verify_status != BaseLoadStatus::Ok) return verify_status;

    *this = std::move(staged);
    return BaseLoadStatus::Ok;
}

bool SegmentedRuntimeImage::apply_delta(
    const Bytes delta_bytes,
    const std::uint16_t expected_runtime_version) {
    if (!has_base_ || delta_bytes.size() < 4U) return false;
    const std::uint32_t fmt = support::get_be32(delta_bytes.data());
    if (fmt == magic || fmt == word_magic) {
        std::vector<std::byte> current_sxrs;
        if (!materialize_sxrs(current_sxrs) ||
            !apply_state_delta(current_sxrs, delta_bytes, current_sxrs)) {
            return false;
        }
        return load_raw_sxrs(current_sxrs, expected_runtime_version) == BaseLoadStatus::Ok;
    }
    if (fmt != srd2_magic || delta_bytes.size() < srd2_header_size + srd2_footer_size) {
        return false;
    }
    const std::size_t crc_offset = delta_bytes.size() - srd2_footer_size;
    if (support::crc32c(delta_bytes.first(crc_offset)) !=
        support::get_be32(delta_bytes.data() + crc_offset)) {
        return false;
    }

    const std::uint32_t prev_head_crc = support::get_be32(delta_bytes.data() + 4U);
    const std::uint32_t next_head_crc = support::get_be32(delta_bytes.data() + 8U);
    const std::uint32_t next_prefix_len = support::get_be32(delta_bytes.data() + 12U);
    const std::uint32_t base_archived = support::get_be32(delta_bytes.data() + 16U);
    const std::uint32_t base_completed = support::get_be32(delta_bytes.data() + 20U);
    const std::uint16_t section_mask = support::get_be16(delta_bytes.data() + 24U);

    if ((section_mask & ~kAllSectionsMask) != 0U) return false;
    if (support::crc32c(head_) != prev_head_crc) return false;
    if (base_archived != archived_count_ || base_completed != completed_count_) return false;

    Bytes cursor = delta_bytes.subspan(srd2_header_size, crc_offset - srd2_header_size);

    // Stage mutations locally so a malformed delta leaves SegmentedRuntimeImage untouched.
    std::vector<std::byte> next_head = head_;
    if ((section_mask & kSectionHead) != 0U) {
        if (cursor.size() < 4U) return false;
        const std::uint32_t patch_len = support::get_be32(cursor.data());
        cursor = cursor.subspan(4U);
        if (patch_len > cursor.size()) return false;
        if (!apply_state_delta(head_, cursor.first(patch_len), next_head)) return false;
        cursor = cursor.subspan(patch_len);
    }
    if (next_head.size() < 6U || next_prefix_len + 4U > next_head.size() ||
        support::crc32c(next_head) != next_head_crc) {
        return false;
    }
    for (std::size_t z = 0; z < 4U; ++z) {
        if (next_head[next_prefix_len + z] != std::byte{}) return false;
    }
    const std::uint32_t head_magic = support::get_be32(next_head.data());
    const std::uint16_t head_ver = support::get_be16(next_head.data() + 4U);
    if (head_magic != sxrs_magic ||
        (expected_runtime_version != 0U && head_ver != expected_runtime_version)) {
        return false;
    }

    struct PendingSlotEdit final {
        std::uint32_t slot{};
        std::uint16_t raw_len{};
        Bytes framed;
    };
    std::vector<PendingSlotEdit> parent_edits;
    std::vector<std::byte> slot_unpack;
    if ((section_mask & kSectionParents) != 0U) {
        if (cursor.size() < 2U) return false;
        const std::uint16_t count = support::get_be16(cursor.data());
        cursor = cursor.subspan(2U);
        if (count == 0U) return false;
        parent_edits.reserve(count);
        for (std::uint16_t i = 0; i < count; ++i) {
            if (cursor.size() < 6U) return false;
            const std::uint32_t slot_idx = support::get_be32(cursor.data());
            const std::uint16_t framed_len = support::get_be16(cursor.data() + 4U);
            cursor = cursor.subspan(6U);
            if (slot_idx >= parent_capacity_ || framed_len > cursor.size()) return false;
            std::uint16_t raw_len = 0U;
            Bytes framed_slice{};
            if (framed_len != 0U) {
                Bytes sub = cursor.first(framed_len);
                slot_unpack.clear();
                if (!consume_framed16_validate(sub, raw_len, framed_slice, &slot_unpack) ||
                    !sub.empty() || slot_unpack.size() < 16U ||
                    support::get_be64(slot_unpack.data()) != slot_idx) {
                    return false;
                }
            }
            cursor = cursor.subspan(framed_len);
            parent_edits.push_back(PendingSlotEdit{slot_idx, raw_len, framed_slice});
        }
    }

    std::uint16_t appended_archived = 0U;
    Bytes appended_archived_bytes{};
    if ((section_mask & kSectionArchived) != 0U) {
        if (cursor.size() < 6U) return false;
        appended_archived = support::get_be16(cursor.data());
        const std::uint32_t byte_len = support::get_be32(cursor.data() + 2U);
        cursor = cursor.subspan(6U);
        if (appended_archived == 0U || byte_len == 0U || byte_len > cursor.size() ||
            appended_archived > std::numeric_limits<std::uint32_t>::max() - archived_count_) {
            return false;
        }
        appended_archived_bytes = cursor.first(byte_len);
        Bytes check = appended_archived_bytes;
        for (std::uint16_t i = 0; i < appended_archived; ++i) {
            std::uint16_t raw_len{};
            Bytes framed{};
            if (!consume_framed16_validate(check, raw_len, framed, nullptr)) return false;
        }
        if (!check.empty()) return false;
        cursor = cursor.subspan(byte_len);
    }

    std::uint16_t appended_completed = 0U;
    Bytes appended_completed_bytes{};
    if ((section_mask & kSectionCompleted) != 0U) {
        if (cursor.size() < 6U) return false;
        appended_completed = support::get_be16(cursor.data());
        const std::uint32_t byte_len = support::get_be32(cursor.data() + 2U);
        cursor = cursor.subspan(6U);
        if (appended_completed == 0U || byte_len == 0U || byte_len > cursor.size() ||
            appended_completed > std::numeric_limits<std::uint32_t>::max() - completed_count_) {
            return false;
        }
        appended_completed_bytes = cursor.first(byte_len);
        Bytes check = appended_completed_bytes;
        for (std::uint16_t i = 0; i < appended_completed; ++i) {
            std::uint16_t raw_len{};
            Bytes framed{};
            if (!consume_framed16_validate(check, raw_len, framed, nullptr)) return false;
        }
        if (!check.empty()) return false;
        cursor = cursor.subspan(byte_len);
    }

    std::vector<PendingSlotEdit> exec_edits;
    if ((section_mask & kSectionExecutions) != 0U) {
        if (cursor.size() < 2U) return false;
        const std::uint16_t count = support::get_be16(cursor.data());
        cursor = cursor.subspan(2U);
        if (count == 0U) return false;
        exec_edits.reserve(count);
        for (std::uint16_t i = 0; i < count; ++i) {
            if (cursor.size() < 6U) return false;
            const std::uint32_t slot_idx = support::get_be32(cursor.data());
            const std::uint16_t framed_len = support::get_be16(cursor.data() + 4U);
            cursor = cursor.subspan(6U);
            if (slot_idx >= exec_table_capacity_ || framed_len > cursor.size()) return false;
            std::uint16_t raw_len = 0U;
            Bytes framed_slice{};
            if (framed_len != 0U) {
                Bytes sub = cursor.first(framed_len);
                slot_unpack.clear();
                if (!consume_framed16_validate(sub, raw_len, framed_slice, &slot_unpack) ||
                    !sub.empty() || slot_unpack.size() < 32U ||
                    support::get_be64(slot_unpack.data()) != slot_idx) {
                    return false;
                }
            }
            cursor = cursor.subspan(framed_len);
            exec_edits.push_back(PendingSlotEdit{slot_idx, raw_len, framed_slice});
        }
    }

    std::uint32_t new_risk_raw_len = 0U;
    Bytes new_risk_framed{};
    if ((section_mask & kSectionAccountRisk) != 0U) {
        if (cursor.size() < 4U) return false;
        const std::uint32_t framed_len = support::get_be32(cursor.data());
        cursor = cursor.subspan(4U);
        if (framed_len == 0U || framed_len > cursor.size()) return false;
        Bytes sub = cursor.first(framed_len);
        if (!consume_framed32_validate(sub, new_risk_raw_len, new_risk_framed, nullptr) || !sub.empty()) {
            return false;
        }
        cursor = cursor.subspan(framed_len);
    }

    if (!cursor.empty()) return false;

    // Commit validated edits in O(delta).
    head_.swap(next_head);
    prefix_len_ = next_prefix_len;
    runtime_version_ = head_ver;

    for (const auto& edit : parent_edits) {
        auto& dst = parent_slots_[edit.slot];
        const bool was_occupied = dst.raw_size != 0U;
        const bool now_occupied = edit.raw_len != 0U;
        if (!was_occupied && now_occupied) ++non_empty_parents_;
        else if (was_occupied && !now_occupied) --non_empty_parents_;
        dst.raw_size = edit.raw_len;
        dst.framed.assign(edit.framed.begin(), edit.framed.end());
    }

    if (appended_archived != 0U) {
        archived_packed_stream_.insert(
            archived_packed_stream_.end(),
            appended_archived_bytes.begin(),
            appended_archived_bytes.end());
        archived_count_ += appended_archived;
    }

    if (appended_completed != 0U) {
        completed_packed_stream_.insert(
            completed_packed_stream_.end(),
            appended_completed_bytes.begin(),
            appended_completed_bytes.end());
        completed_count_ += appended_completed;
    }

    for (const auto& edit : exec_edits) {
        auto& dst = exec_slots_[edit.slot];
        const bool was_occupied = dst.raw_size != 0U;
        const bool now_occupied = edit.raw_len != 0U;
        if (!was_occupied && now_occupied) ++occupied_execs_;
        else if (was_occupied && !now_occupied) --occupied_execs_;
        dst.raw_size = edit.raw_len;
        dst.framed.assign(edit.framed.begin(), edit.framed.end());
    }

    if (!new_risk_framed.empty()) {
        account_risk_raw_size_ = new_risk_raw_len;
        account_risk_framed_.assign(new_risk_framed.begin(), new_risk_framed.end());
    }
    return true;
}

bool SegmentedRuntimeImage::materialize_sxrs(std::vector<std::byte>& destination) const {
    if (!has_base_ || prefix_len_ + 4U > head_.size()) return false;

    std::uint64_t total_size = head_.size() + 16ULL + 8ULL + 8ULL + 16ULL + account_risk_raw_size_;
    for (const auto& slot : parent_slots_) total_size += slot.raw_size;
    {
        Bytes arch_cursor = archived_packed_stream_;
        for (std::uint32_t i = 0; i < archived_count_; ++i) {
            std::uint16_t raw_len{};
            Bytes framed{};
            if (!consume_framed16_validate(arch_cursor, raw_len, framed, nullptr)) return false;
            total_size += raw_len;
        }
        if (!arch_cursor.empty()) return false;
    }
    {
        Bytes comp_cursor = completed_packed_stream_;
        for (std::uint32_t i = 0; i < completed_count_; ++i) {
            std::uint16_t raw_len{};
            Bytes framed{};
            if (!consume_framed16_validate(comp_cursor, raw_len, framed, nullptr)) return false;
            total_size += raw_len;
        }
        if (!comp_cursor.empty()) return false;
    }
    for (const auto& slot : exec_slots_) total_size += slot.raw_size;

    if (total_size > maximum_image ||
        total_size - (prefix_len_ + 4ULL) > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }

    std::vector<std::byte> out;
    out.reserve(static_cast<std::size_t>(total_size));
    out.insert(out.end(), head_.begin(), head_.end());

    if (!append_u64_noalloc(out, parent_capacity_) ||
        !append_u64_noalloc(out, non_empty_parents_)) {
        return false;
    }
    for (const auto& slot : parent_slots_) {
        if (slot.raw_size == 0U) continue;
        Bytes cur = slot.framed;
        if (!unpack_framed16_noalloc(cur, out) || !cur.empty()) return false;
    }

    if (!append_u64_noalloc(out, archived_count_)) return false;
    {
        Bytes cur = archived_packed_stream_;
        for (std::uint32_t i = 0; i < archived_count_; ++i) {
            if (!unpack_framed16_noalloc(cur, out)) return false;
        }
        if (!cur.empty()) return false;
    }

    if (!append_u64_noalloc(out, completed_count_)) return false;
    {
        Bytes cur = completed_packed_stream_;
        for (std::uint32_t i = 0; i < completed_count_; ++i) {
            if (!unpack_framed16_noalloc(cur, out)) return false;
        }
        if (!cur.empty()) return false;
    }

    if (!append_u64_noalloc(out, exec_table_capacity_) ||
        !append_u64_noalloc(out, occupied_execs_)) {
        return false;
    }
    for (const auto& slot : exec_slots_) {
        if (slot.raw_size == 0U) continue;
        Bytes cur = slot.framed;
        if (!unpack_framed16_noalloc(cur, out) || !cur.empty()) return false;
    }

    if (!unpack_framed32_noalloc(account_risk_framed_, out)) return false;
    if (out.size() != static_cast<std::size_t>(total_size)) return false;

    const auto core_len = static_cast<std::uint32_t>(out.size() - (prefix_len_ + 4U));
    support::put_be32(out.data() + prefix_len_, core_len);
    destination.swap(out);
    return true;
}

void IncrementalStateTracker::reserve(const IncrementalCapacities& capacities) {
    parent_capacity_ = static_cast<std::uint32_t>(capacities.parent_slot_capacity);
    logical_exec_capacity_ = static_cast<std::uint32_t>(capacities.logical_execution_capacity);
    exec_table_capacity_ = static_cast<std::uint32_t>(capacities.execution_table_capacity);

    const std::size_t head_cap = capacities.max_head_bytes + 256U;
    committed_head_.reserve(head_cap);
    committed_head_framed_.reserve(head_cap + 16U);
    staged_head_.reserve(head_cap);
    staged_head_framed_.reserve(head_cap + 16U);
    staged_head_patch_.reserve(head_cap + 64U);

    parent_occupancy_bits_.assign((capacities.parent_slot_capacity + 63U) / 64U, 0ULL);
    parent_raw_sizes_.assign(capacities.parent_slot_capacity, std::uint16_t{0});
    parent_framed_sizes_.assign(capacities.parent_slot_capacity, std::uint16_t{0});
    parent_framed_pool_.resize(capacities.parent_slot_capacity * kMaxFramedParentSlotBytes);

    archived_packed_stream_.clear();
    archived_packed_stream_.reserve(
        (capacities.archived_child_capacity + 8U) * kMaxFramedArchivedChildBytes);

    completed_packed_stream_.clear();
    completed_packed_stream_.reserve(
        (capacities.completed_parent_capacity + 8U) * kMaxFramedCompletedParentBytes);

    exec_occupancy_bits_.assign((capacities.execution_table_capacity + 63U) / 64U, 0ULL);
    exec_slot_to_pool_.assign(capacities.execution_table_capacity, std::numeric_limits<std::uint32_t>::max());
    exec_raw_sizes_.assign(capacities.logical_execution_capacity, std::uint16_t{0});
    exec_framed_sizes_.assign(capacities.logical_execution_capacity, std::uint16_t{0});
    exec_framed_pool_.resize(capacities.logical_execution_capacity * kMaxFramedExecutionSlotBytes);

    const std::size_t risk_cap = std::max<std::size_t>(64U, capacities.max_account_risk_bytes + 32U);
    committed_account_risk_raw_.reserve(risk_cap);
    committed_account_risk_framed_.reserve(risk_cap + 16U);
    staged_account_risk_raw_.reserve(risk_cap);
    staged_account_risk_framed_.reserve(risk_cap + 16U);

    staged_parents_.reserve(capacities.parent_slot_capacity);
    staged_parents_arena_.reserve(
        capacities.parent_slot_capacity * kMaxFramedParentSlotBytes + 256U);

    const std::size_t max_archived_per_batch = std::min<std::size_t>(
        capacities.archived_child_capacity + 8U,
        capacities.parent_slot_capacity * 8U + 16U);
    staged_archived_arena_.reserve(max_archived_per_batch * kMaxFramedArchivedChildBytes);
    staged_completed_arena_.reserve(
        (capacities.parent_slot_capacity + 8U) * kMaxFramedCompletedParentBytes);

    const std::size_t max_exec_step =
        std::min<std::size_t>(capacities.logical_execution_capacity, 128U);
    staged_execs_.reserve(capacities.logical_execution_capacity);
    staged_execs_arena_.reserve(max_exec_step * kMaxFramedExecutionSlotBytes + 1024U);

    pack_scratch_.reserve(std::max({head_cap, kMaxRawParentSlotBytes, risk_cap}) + 64U);

    committed_non_empty_parents_ = 0U;
    total_parent_raw_bytes_ = 0U;
    total_parent_framed_bytes_ = 0U;
    committed_archived_count_ = 0U;
    total_archived_raw_bytes_ = 0U;
    committed_completed_count_ = 0U;
    total_completed_raw_bytes_ = 0U;
    committed_occupied_execs_ = 0U;
    next_exec_pool_index_ = 0U;
    total_exec_raw_bytes_ = 0U;
    total_exec_framed_bytes_ = 0U;
    has_committed_ = false;
    stage_active_ = false;
    stage_valid_ = false;
    reserved_ = true;
}

bool IncrementalStateTracker::seed_from_sxrs(
    const Bytes sxrs_bytes,
    const std::uint16_t expected_runtime_version) {
    if (!reserved_) return false;
    ParsedSxrsView parsed;
    if (parse_sxrs_view(sxrs_bytes, expected_runtime_version, parsed) != BaseLoadStatus::Ok) {
        return false;
    }
    if (parsed.parent_capacity != parent_capacity_ ||
        parsed.exec_table_capacity != exec_table_capacity_ ||
        parsed.executions.size() > logical_exec_capacity_) {
        return false;
    }

    // Reset all committed sections cleanly within reserved storage.
    std::fill(parent_occupancy_bits_.begin(), parent_occupancy_bits_.end(), 0ULL);
    std::fill(parent_raw_sizes_.begin(), parent_raw_sizes_.end(), std::uint16_t{0});
    std::fill(parent_framed_sizes_.begin(), parent_framed_sizes_.end(), std::uint16_t{0});
    committed_non_empty_parents_ = 0U;
    total_parent_raw_bytes_ = 0U;
    total_parent_framed_bytes_ = 0U;

    archived_packed_stream_.clear();
    committed_archived_count_ = 0U;
    total_archived_raw_bytes_ = 0U;

    completed_packed_stream_.clear();
    committed_completed_count_ = 0U;
    total_completed_raw_bytes_ = 0U;

    std::fill(exec_occupancy_bits_.begin(), exec_occupancy_bits_.end(), 0ULL);
    std::fill(exec_slot_to_pool_.begin(), exec_slot_to_pool_.end(), std::numeric_limits<std::uint32_t>::max());
    std::fill(exec_raw_sizes_.begin(), exec_raw_sizes_.end(), std::uint16_t{0});
    std::fill(exec_framed_sizes_.begin(), exec_framed_sizes_.end(), std::uint16_t{0});
    committed_occupied_execs_ = 0U;
    next_exec_pool_index_ = 0U;
    total_exec_raw_bytes_ = 0U;
    total_exec_framed_bytes_ = 0U;

    const std::size_t head_len = parsed.prefix.size() + 4U + parsed.active_core_head.size();
    if (head_len > committed_head_.capacity()) committed_head_.reserve(head_len + 128U);
    if (head_len + 16U > committed_head_framed_.capacity()) committed_head_framed_.reserve(head_len + 144U);
    committed_head_.clear();
    committed_head_.insert(committed_head_.end(), parsed.prefix.begin(), parsed.prefix.end());
    committed_head_.insert(committed_head_.end(), 4U, std::byte{});
    committed_head_.insert(
        committed_head_.end(),
        parsed.active_core_head.begin(),
        parsed.active_core_head.end());
    committed_prefix_len_ = parsed.prefix_len;
    committed_head_crc_ = support::crc32c(committed_head_);
    committed_head_framed_.clear();
    if (!pack_framed32_cold(committed_head_, pack_scratch_, committed_head_framed_)) return false;

    std::vector<std::byte> slot_framed;
    slot_framed.reserve(kMaxFramedParentSlotBytes);
    for (const auto& entry : parsed.parents) {
        if (entry.raw.size() > kMaxRawParentSlotBytes) return false;
        slot_framed.clear();
        std::uint16_t framed_len{};
        if (!pack_framed16_into(entry.raw, pack_scratch_, slot_framed, &framed_len) ||
            framed_len > kMaxFramedParentSlotBytes) {
            return false;
        }
        std::memcpy(
            parent_framed_pool_.data() + static_cast<std::size_t>(entry.slot) * kMaxFramedParentSlotBytes,
            slot_framed.data(),
            framed_len);
        parent_raw_sizes_[entry.slot] = static_cast<std::uint16_t>(entry.raw.size());
        parent_framed_sizes_[entry.slot] = framed_len;
        parent_occupancy_bits_[entry.slot >> 6U] |= (std::uint64_t{1U} << (entry.slot & 63U));
        ++committed_non_empty_parents_;
        total_parent_raw_bytes_ += entry.raw.size();
        total_parent_framed_bytes_ += framed_len;
    }

    for (const auto& raw_child : parsed.archived) {
        if (!pack_framed16_cold(raw_child, pack_scratch_, archived_packed_stream_)) return false;
        ++committed_archived_count_;
        total_archived_raw_bytes_ += raw_child.size();
    }

    for (const auto& raw_parent : parsed.completed) {
        if (!pack_framed16_cold(raw_parent, pack_scratch_, completed_packed_stream_)) return false;
        ++committed_completed_count_;
        total_completed_raw_bytes_ += raw_parent.size();
    }

    for (const auto& entry : parsed.executions) {
        if (entry.raw.size() > kMaxRawExecutionSlotBytes ||
            next_exec_pool_index_ >= logical_exec_capacity_) {
            return false;
        }
        slot_framed.clear();
        std::uint16_t framed_len{};
        if (!pack_framed16_into(entry.raw, pack_scratch_, slot_framed, &framed_len) ||
            framed_len > kMaxFramedExecutionSlotBytes) {
            return false;
        }
        const std::uint32_t pool_idx = next_exec_pool_index_++;
        exec_slot_to_pool_[entry.slot] = pool_idx;
        exec_raw_sizes_[pool_idx] = static_cast<std::uint16_t>(entry.raw.size());
        exec_framed_sizes_[pool_idx] = framed_len;
        std::memcpy(
            exec_framed_pool_.data() + static_cast<std::size_t>(pool_idx) * kMaxFramedExecutionSlotBytes,
            slot_framed.data(),
            framed_len);
        exec_occupancy_bits_[entry.slot >> 6U] |= (std::uint64_t{1U} << (entry.slot & 63U));
        ++committed_occupied_execs_;
        total_exec_raw_bytes_ += entry.raw.size();
        total_exec_framed_bytes_ += framed_len;
    }

    committed_account_risk_raw_.assign(parsed.account_risk.begin(), parsed.account_risk.end());
    committed_account_risk_framed_.clear();
    if (!pack_framed32_cold(committed_account_risk_raw_, pack_scratch_, committed_account_risk_framed_)) {
        return false;
    }

    stage_active_ = false;
    stage_valid_ = false;
    has_committed_ = true;
    return true;
}

void IncrementalStateTracker::begin_stage(
    const Bytes runtime_prefix,
    const Bytes active_core_head,
    const std::uint32_t base_archived_count,
    const std::uint32_t base_completed_count) noexcept {
    stage_active_ = true;
    stage_valid_ = reserved_;
    staged_parents_.clear();
    staged_parents_arena_.clear();
    staged_archived_appended_ = 0U;
    staged_archived_raw_bytes_ = 0U;
    staged_archived_arena_.clear();
    staged_completed_appended_ = 0U;
    staged_completed_raw_bytes_ = 0U;
    staged_completed_arena_.clear();
    staged_execs_.clear();
    staged_execs_arena_.clear();
    staged_account_risk_changed_ = false;
    staged_account_risk_raw_.clear();
    staged_account_risk_framed_.clear();

    staged_base_archived_count_ = base_archived_count;
    staged_base_completed_count_ = base_completed_count;
    if (has_committed_ &&
        (base_archived_count != committed_archived_count_ ||
         base_completed_count != committed_completed_count_)) {
        stage_valid_ = false;
        return;
    }

    if (runtime_prefix.size() > std::numeric_limits<std::uint32_t>::max()) {
        stage_valid_ = false;
        return;
    }
    staged_prefix_len_ = static_cast<std::uint32_t>(runtime_prefix.size());
    staged_head_.clear();
    const std::size_t needed_head = runtime_prefix.size() + 4U + active_core_head.size();
    if (needed_head > staged_head_.capacity()) {
        stage_valid_ = false;
        return;
    }
    staged_head_.insert(staged_head_.end(), runtime_prefix.begin(), runtime_prefix.end());
    staged_head_.insert(staged_head_.end(), 4U, std::byte{});
    staged_head_.insert(staged_head_.end(), active_core_head.begin(), active_core_head.end());
    staged_head_crc_ = support::crc32c(staged_head_);
    staged_head_framed_.clear();
    if (!pack_framed32_into(staged_head_, pack_scratch_, staged_head_framed_)) {
        stage_valid_ = false;
    }
}

bool IncrementalStateTracker::stage_parent_slot(
    const std::size_t slot,
    const Bytes raw_slot_bytes) noexcept {
    if (!stage_active_ || !stage_valid_ || slot >= parent_capacity_ ||
        raw_slot_bytes.size() > kMaxRawParentSlotBytes ||
        staged_parents_.size() >= staged_parents_.capacity()) {
        stage_valid_ = false;
        return false;
    }
    const std::size_t offset = staged_parents_arena_.size();
    std::uint16_t framed_len = 0U;
    if (!raw_slot_bytes.empty()) {
        if (!pack_framed16_into(raw_slot_bytes, pack_scratch_, staged_parents_arena_, &framed_len) ||
            framed_len > kMaxFramedParentSlotBytes) {
            stage_valid_ = false;
            return false;
        }
    }
    staged_parents_.push_back(StagedSlot{
        static_cast<std::uint32_t>(slot),
        static_cast<std::uint16_t>(raw_slot_bytes.size()),
        framed_len,
        offset,
    });
    return true;
}

bool IncrementalStateTracker::stage_archived_child(const Bytes raw_child_bytes) noexcept {
    if (!stage_active_ || !stage_valid_ || raw_child_bytes.empty() ||
        raw_child_bytes.size() > kMaxRawArchivedChildBytes ||
        staged_archived_appended_ == std::numeric_limits<std::uint16_t>::max()) {
        stage_valid_ = false;
        return false;
    }
    if (!pack_framed16_into(raw_child_bytes, pack_scratch_, staged_archived_arena_)) {
        stage_valid_ = false;
        return false;
    }
    ++staged_archived_appended_;
    staged_archived_raw_bytes_ += raw_child_bytes.size();
    return true;
}

bool IncrementalStateTracker::stage_completed_parent(const Bytes raw_parent_bytes) noexcept {
    if (!stage_active_ || !stage_valid_ || raw_parent_bytes.empty() ||
        raw_parent_bytes.size() > kMaxRawCompletedParentBytes ||
        staged_completed_appended_ == std::numeric_limits<std::uint16_t>::max()) {
        stage_valid_ = false;
        return false;
    }
    if (!pack_framed16_into(raw_parent_bytes, pack_scratch_, staged_completed_arena_)) {
        stage_valid_ = false;
        return false;
    }
    ++staged_completed_appended_;
    staged_completed_raw_bytes_ += raw_parent_bytes.size();
    return true;
}

bool IncrementalStateTracker::stage_execution_slot(
    const std::size_t slot,
    const Bytes raw_exec_bytes) noexcept {
    if (!stage_active_ || !stage_valid_ || slot >= exec_table_capacity_ ||
        raw_exec_bytes.size() > kMaxRawExecutionSlotBytes ||
        staged_execs_.size() >= staged_execs_.capacity()) {
        stage_valid_ = false;
        return false;
    }
    const std::size_t offset = staged_execs_arena_.size();
    std::uint16_t framed_len = 0U;
    if (!raw_exec_bytes.empty()) {
        if (!pack_framed16_into(raw_exec_bytes, pack_scratch_, staged_execs_arena_, &framed_len) ||
            framed_len > kMaxFramedExecutionSlotBytes) {
            stage_valid_ = false;
            return false;
        }
    }
    staged_execs_.push_back(StagedSlot{
        static_cast<std::uint32_t>(slot),
        static_cast<std::uint16_t>(raw_exec_bytes.size()),
        framed_len,
        offset,
    });
    return true;
}

bool IncrementalStateTracker::stage_account_risk(const Bytes raw_account_risk_bytes) noexcept {
    if (!stage_active_ || !stage_valid_ || raw_account_risk_bytes.empty() ||
        raw_account_risk_bytes.size() > staged_account_risk_raw_.capacity()) {
        stage_valid_ = false;
        return false;
    }
    if (has_committed_ &&
        raw_account_risk_bytes.size() == committed_account_risk_raw_.size() &&
        std::memcmp(
            raw_account_risk_bytes.data(),
            committed_account_risk_raw_.data(),
            raw_account_risk_bytes.size()) == 0) {
        staged_account_risk_changed_ = false;
        return true;
    }
    staged_account_risk_raw_.clear();
    staged_account_risk_raw_.insert(
        staged_account_risk_raw_.end(),
        raw_account_risk_bytes.begin(),
        raw_account_risk_bytes.end());
    staged_account_risk_framed_.clear();
    if (!pack_framed32_into(staged_account_risk_raw_, pack_scratch_, staged_account_risk_framed_)) {
        stage_valid_ = false;
        return false;
    }
    staged_account_risk_changed_ = true;
    return true;
}

bool IncrementalStateTracker::finalize_stage(
    const bool starts_new_dispatch,
    std::vector<std::byte>& delta_out) noexcept {
    delta_out.clear();
    if (!stage_active_ || !stage_valid_) return false;

    if (staged_parents_.size() > 1U) {
        std::sort(
            staged_parents_.begin(),
            staged_parents_.end(),
            [](const StagedSlot& a, const StagedSlot& b) { return a.slot < b.slot; });
    }
    if (staged_execs_.size() > 1U) {
        std::sort(
            staged_execs_.begin(),
            staged_execs_.end(),
            [](const StagedSlot& a, const StagedSlot& b) { return a.slot < b.slot; });
    }

    projected_non_empty_parents_ = committed_non_empty_parents_;
    projected_parent_raw_bytes_ = total_parent_raw_bytes_;
    projected_parent_framed_bytes_ = total_parent_framed_bytes_;
    for (const auto& edit : staged_parents_) {
        const std::uint16_t old_raw = parent_raw_sizes_[edit.slot];
        const std::uint16_t old_framed = parent_framed_sizes_[edit.slot];
        if (old_raw == 0U && edit.raw_size != 0U) ++projected_non_empty_parents_;
        else if (old_raw != 0U && edit.raw_size == 0U) --projected_non_empty_parents_;
        projected_parent_raw_bytes_ = projected_parent_raw_bytes_ - old_raw + edit.raw_size;
        projected_parent_framed_bytes_ = projected_parent_framed_bytes_ - old_framed + edit.framed_size;
    }

    projected_occupied_execs_ = committed_occupied_execs_;
    projected_exec_raw_bytes_ = total_exec_raw_bytes_;
    projected_exec_framed_bytes_ = total_exec_framed_bytes_;
    std::uint32_t new_exec_pool_allocs = 0U;
    for (const auto& edit : staged_execs_) {
        const std::uint32_t pool_idx = exec_slot_to_pool_[edit.slot];
        const bool had_entry = pool_idx != std::numeric_limits<std::uint32_t>::max();
        const std::uint16_t old_raw = had_entry ? exec_raw_sizes_[pool_idx] : 0U;
        const std::uint16_t old_framed = had_entry ? exec_framed_sizes_[pool_idx] : 0U;
        if (!had_entry && edit.raw_size != 0U) ++new_exec_pool_allocs;
        if (old_raw == 0U && edit.raw_size != 0U) ++projected_occupied_execs_;
        else if (old_raw != 0U && edit.raw_size == 0U) --projected_occupied_execs_;
        projected_exec_raw_bytes_ = projected_exec_raw_bytes_ - old_raw + edit.raw_size;
        projected_exec_framed_bytes_ = projected_exec_framed_bytes_ - old_framed + edit.framed_size;
    }
    if (next_exec_pool_index_ + new_exec_pool_allocs > logical_exec_capacity_) {
        stage_valid_ = false;
        return false;
    }

    const std::size_t proj_archived_raw = total_archived_raw_bytes_ + staged_archived_raw_bytes_;
    const std::size_t proj_archived_framed =
        archived_packed_stream_.size() + staged_archived_arena_.size();
    if (proj_archived_framed > archived_packed_stream_.capacity()) {
        stage_valid_ = false;
        return false;
    }

    const std::size_t proj_completed_raw = total_completed_raw_bytes_ + staged_completed_raw_bytes_;
    const std::size_t proj_completed_framed =
        completed_packed_stream_.size() + staged_completed_arena_.size();
    if (proj_completed_framed > completed_packed_stream_.capacity()) {
        stage_valid_ = false;
        return false;
    }

    const std::size_t proj_risk_raw = staged_account_risk_changed_
        ? staged_account_risk_raw_.size()
        : committed_account_risk_raw_.size();
    const std::size_t proj_risk_framed = staged_account_risk_changed_
        ? staged_account_risk_framed_.size()
        : committed_account_risk_framed_.size();
    if (proj_risk_raw == 0U || proj_risk_framed == 0U) {
        stage_valid_ = false;
        return false;
    }

    projected_raw_sxrs_bytes_ =
        staged_head_.size() +
        16U + projected_parent_raw_bytes_ +
        8U + proj_archived_raw +
        8U + proj_completed_raw +
        16U + projected_exec_raw_bytes_ +
        proj_risk_raw;

    projected_packed_base_bytes_ =
        sbp2_header_size +
        staged_head_framed_.size() +
        projected_parent_framed_bytes_ +
        proj_archived_framed +
        proj_completed_framed +
        projected_exec_framed_bytes_ +
        proj_risk_framed +
        sbp2_footer_size;

    if (!has_committed_) {
        // First batch on a brand-new runtime must establish a base; no delta exists yet.
        return true;
    }

    // Encode SRD2 structured delta without touching retained historical sections.
    std::uint16_t section_mask = 0U;
    const bool head_changed =
        staged_head_.size() != committed_head_.size() ||
        staged_head_crc_ != committed_head_crc_ ||
        std::memcmp(staged_head_.data(), committed_head_.data(), staged_head_.size()) != 0;
    if (head_changed) {
        (void)starts_new_dispatch;
        bool patch_ok = false;
        if (committed_head_.size() == staged_head_.size() &&
            staged_head_patch_.capacity() >= header_size &&
            staged_head_.size() <= maximum_image) {
            staged_head_patch_.resize(header_size);
            support::put_be32(staged_head_patch_.data(), word_magic);
            support::put_be32(
                staged_head_patch_.data() + 4U,
                static_cast<std::uint32_t>(committed_head_.size()));
            support::put_be32(
                staged_head_patch_.data() + 8U,
                static_cast<std::uint32_t>(staged_head_.size()));
            support::put_be32(staged_head_patch_.data() + 12U, committed_head_crc_);
            support::put_be32(staged_head_patch_.data() + 16U, staged_head_crc_);
            patch_ok = true;
            for (std::size_t offset = 0U; offset < staged_head_.size(); offset += 8U) {
                const auto length = std::min<std::size_t>(8U, staged_head_.size() - offset);
                if (std::memcmp(
                        committed_head_.data() + offset,
                        staged_head_.data() + offset,
                        length) == 0) {
                    continue;
                }
                if (4U + length > staged_head_patch_.capacity() - staged_head_patch_.size()) {
                    staged_head_patch_.clear();
                    patch_ok = false;
                    break;
                }
                const auto start = staged_head_patch_.size();
                staged_head_patch_.resize(start + 4U + length);
                support::put_be32(
                    staged_head_patch_.data() + start,
                    static_cast<std::uint32_t>(offset));
                std::memcpy(
                    staged_head_patch_.data() + start + 4U,
                    staged_head_.data() + offset,
                    length);
            }
        }
        if (!patch_ok && !encoder_.encode(committed_head_, staged_head_, staged_head_patch_)) {
            return false;
        }
        section_mask |= kSectionHead;
    }
    if (!staged_parents_.empty()) section_mask |= kSectionParents;
    if (staged_archived_appended_ != 0U) section_mask |= kSectionArchived;
    if (staged_completed_appended_ != 0U) section_mask |= kSectionCompleted;
    if (!staged_execs_.empty()) section_mask |= kSectionExecutions;
    if (staged_account_risk_changed_) section_mask |= kSectionAccountRisk;

    if (delta_out.capacity() < srd2_header_size + srd2_footer_size) return false;
    delta_out.resize(srd2_header_size);
    support::put_be32(delta_out.data(), srd2_magic);
    support::put_be32(delta_out.data() + 4U, committed_head_crc_);
    support::put_be32(delta_out.data() + 8U, staged_head_crc_);
    support::put_be32(delta_out.data() + 12U, staged_prefix_len_);
    support::put_be32(delta_out.data() + 16U, staged_base_archived_count_);
    support::put_be32(delta_out.data() + 20U, staged_base_completed_count_);
    support::put_be16(delta_out.data() + 24U, section_mask);

    if ((section_mask & kSectionHead) != 0U) {
        if (!append_u32_noalloc(delta_out, static_cast<std::uint32_t>(staged_head_patch_.size())) ||
            !append_raw_noalloc(delta_out, staged_head_patch_)) {
            delta_out.clear();
            return false;
        }
    }
    if ((section_mask & kSectionParents) != 0U) {
        if (!append_u16_noalloc(delta_out, static_cast<std::uint16_t>(staged_parents_.size()))) {
            delta_out.clear();
            return false;
        }
        for (const auto& edit : staged_parents_) {
            const Bytes slice{staged_parents_arena_.data() + edit.offset, edit.framed_size};
            if (!append_u32_noalloc(delta_out, edit.slot) ||
                !append_u16_noalloc(delta_out, edit.framed_size) ||
                !append_raw_noalloc(delta_out, slice)) {
                delta_out.clear();
                return false;
            }
        }
    }
    if ((section_mask & kSectionArchived) != 0U) {
        if (!append_u16_noalloc(delta_out, staged_archived_appended_) ||
            !append_u32_noalloc(delta_out, static_cast<std::uint32_t>(staged_archived_arena_.size())) ||
            !append_raw_noalloc(delta_out, staged_archived_arena_)) {
            delta_out.clear();
            return false;
        }
    }
    if ((section_mask & kSectionCompleted) != 0U) {
        if (!append_u16_noalloc(delta_out, staged_completed_appended_) ||
            !append_u32_noalloc(delta_out, static_cast<std::uint32_t>(staged_completed_arena_.size())) ||
            !append_raw_noalloc(delta_out, staged_completed_arena_)) {
            delta_out.clear();
            return false;
        }
    }
    if ((section_mask & kSectionExecutions) != 0U) {
        if (!append_u16_noalloc(delta_out, static_cast<std::uint16_t>(staged_execs_.size()))) {
            delta_out.clear();
            return false;
        }
        for (const auto& edit : staged_execs_) {
            const Bytes slice{staged_execs_arena_.data() + edit.offset, edit.framed_size};
            if (!append_u32_noalloc(delta_out, edit.slot) ||
                !append_u16_noalloc(delta_out, edit.framed_size) ||
                !append_raw_noalloc(delta_out, slice)) {
                delta_out.clear();
                return false;
            }
        }
    }
    if ((section_mask & kSectionAccountRisk) != 0U) {
        if (!append_u32_noalloc(
                delta_out,
                static_cast<std::uint32_t>(staged_account_risk_framed_.size())) ||
            !append_raw_noalloc(delta_out, staged_account_risk_framed_)) {
            delta_out.clear();
            return false;
        }
    }

    const std::uint32_t crc = support::crc32c(delta_out);
    if (!append_u32_noalloc(delta_out, crc)) {
        delta_out.clear();
        return false;
    }
    return true;
}

bool IncrementalStateTracker::materialize_projected_packed_base(
    std::vector<std::byte>& destination) const noexcept {
    destination.clear();
    if (!stage_active_ || !stage_valid_ ||
        destination.capacity() < projected_packed_base_bytes_) {
        return false;
    }

    const std::uint32_t proj_archived_count = committed_archived_count_ + staged_archived_appended_;
    const std::uint32_t proj_archived_bytes =
        static_cast<std::uint32_t>(archived_packed_stream_.size() + staged_archived_arena_.size());
    const std::uint32_t proj_completed_count = committed_completed_count_ + staged_completed_appended_;
    const std::uint32_t proj_completed_bytes =
        static_cast<std::uint32_t>(completed_packed_stream_.size() + staged_completed_arena_.size());
    const Bytes risk_framed = staged_account_risk_changed_
        ? Bytes{staged_account_risk_framed_}
        : Bytes{committed_account_risk_framed_};

    destination.resize(sbp2_header_size);
    support::put_be32(destination.data(), sbp2_magic);
    support::put_be32(destination.data() + 4U, staged_prefix_len_);
    support::put_be32(destination.data() + 8U, static_cast<std::uint32_t>(staged_head_framed_.size()));
    support::put_be32(destination.data() + 12U, parent_capacity_);
    support::put_be32(destination.data() + 16U, projected_non_empty_parents_);
    support::put_be32(destination.data() + 20U, static_cast<std::uint32_t>(projected_parent_framed_bytes_));
    support::put_be32(destination.data() + 24U, proj_archived_count);
    support::put_be32(destination.data() + 28U, proj_archived_bytes);
    support::put_be32(destination.data() + 32U, proj_completed_count);
    support::put_be32(destination.data() + 36U, proj_completed_bytes);
    support::put_be32(destination.data() + 40U, exec_table_capacity_);
    support::put_be32(destination.data() + 44U, projected_occupied_execs_);
    support::put_be32(destination.data() + 48U, static_cast<std::uint32_t>(projected_exec_framed_bytes_));
    support::put_be32(destination.data() + 52U, static_cast<std::uint32_t>(risk_framed.size()));

    if (!append_raw_noalloc(destination, staged_head_framed_)) return false;

    // 2-way ascending merge of committed parent_occupancy_bits_ and sorted staged_parents_
    std::size_t staged_p_idx = 0U;
    for (std::size_t word_idx = 0U; word_idx < parent_occupancy_bits_.size(); ++word_idx) {
        std::uint64_t word = parent_occupancy_bits_[word_idx];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const auto committed_slot = static_cast<std::uint32_t>((word_idx << 6U) + bit);
            while (staged_p_idx < staged_parents_.size() &&
                   staged_parents_[staged_p_idx].slot < committed_slot) {
                const auto& st = staged_parents_[staged_p_idx++];
                if (st.framed_size != 0U &&
                    !append_raw_noalloc(
                        destination,
                        Bytes{staged_parents_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            }
            if (staged_p_idx < staged_parents_.size() &&
                staged_parents_[staged_p_idx].slot == committed_slot) {
                const auto& st = staged_parents_[staged_p_idx++];
                if (st.framed_size != 0U &&
                    !append_raw_noalloc(
                        destination,
                        Bytes{staged_parents_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            } else {
                const std::uint16_t flen = parent_framed_sizes_[committed_slot];
                if (!append_raw_noalloc(
                        destination,
                        Bytes{parent_framed_pool_.data() +
                                  static_cast<std::size_t>(committed_slot) * kMaxFramedParentSlotBytes,
                              flen})) {
                    return false;
                }
            }
            word &= (word - 1ULL);
        }
    }
    while (staged_p_idx < staged_parents_.size()) {
        const auto& st = staged_parents_[staged_p_idx++];
        if (st.framed_size != 0U &&
            !append_raw_noalloc(
                destination,
                Bytes{staged_parents_arena_.data() + st.offset, st.framed_size})) {
            return false;
        }
    }

    if (!append_raw_noalloc(destination, archived_packed_stream_) ||
        !append_raw_noalloc(destination, staged_archived_arena_) ||
        !append_raw_noalloc(destination, completed_packed_stream_) ||
        !append_raw_noalloc(destination, staged_completed_arena_)) {
        return false;
    }

    // 2-way ascending merge of committed exec_occupancy_bits_ and sorted staged_execs_
    std::size_t staged_e_idx = 0U;
    for (std::size_t word_idx = 0U; word_idx < exec_occupancy_bits_.size(); ++word_idx) {
        std::uint64_t word = exec_occupancy_bits_[word_idx];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const auto committed_slot = static_cast<std::uint32_t>((word_idx << 6U) + bit);
            while (staged_e_idx < staged_execs_.size() &&
                   staged_execs_[staged_e_idx].slot < committed_slot) {
                const auto& st = staged_execs_[staged_e_idx++];
                if (st.framed_size != 0U &&
                    !append_raw_noalloc(
                        destination,
                        Bytes{staged_execs_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            }
            if (staged_e_idx < staged_execs_.size() &&
                staged_execs_[staged_e_idx].slot == committed_slot) {
                const auto& st = staged_execs_[staged_e_idx++];
                if (st.framed_size != 0U &&
                    !append_raw_noalloc(
                        destination,
                        Bytes{staged_execs_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            } else {
                const std::uint32_t pool_idx = exec_slot_to_pool_[committed_slot];
                const std::uint16_t flen = exec_framed_sizes_[pool_idx];
                if (!append_raw_noalloc(
                        destination,
                        Bytes{exec_framed_pool_.data() +
                                  static_cast<std::size_t>(pool_idx) * kMaxFramedExecutionSlotBytes,
                              flen})) {
                    return false;
                }
            }
            word &= (word - 1ULL);
        }
    }
    while (staged_e_idx < staged_execs_.size()) {
        const auto& st = staged_execs_[staged_e_idx++];
        if (st.framed_size != 0U &&
            !append_raw_noalloc(
                destination,
                Bytes{staged_execs_arena_.data() + st.offset, st.framed_size})) {
            return false;
        }
    }

    if (!append_raw_noalloc(destination, risk_framed)) return false;
    const std::uint32_t crc = support::crc32c(destination);
    if (!append_u32_noalloc(destination, crc)) return false;
    if (destination.size() != projected_packed_base_bytes_) {
        destination.clear();
        return false;
    }
    return true;
}

bool IncrementalStateTracker::materialize_projected_sxrs(
    std::vector<std::byte>& destination) const noexcept {
    destination.clear();
    if (!stage_active_ || !stage_valid_ ||
        destination.capacity() < projected_raw_sxrs_bytes_ ||
        projected_raw_sxrs_bytes_ - (staged_prefix_len_ + 4U) >
            std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }

    if (!append_raw_noalloc(destination, staged_head_)) return false;
    if (!append_u64_noalloc(destination, parent_capacity_) ||
        !append_u64_noalloc(destination, projected_non_empty_parents_)) {
        return false;
    }

    std::size_t staged_p_idx = 0U;
    auto emit_parent_framed = [&](Bytes framed) noexcept {
        return unpack_framed16_noalloc(framed, destination) && framed.empty();
    };
    for (std::size_t word_idx = 0U; word_idx < parent_occupancy_bits_.size(); ++word_idx) {
        std::uint64_t word = parent_occupancy_bits_[word_idx];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const auto committed_slot = static_cast<std::uint32_t>((word_idx << 6U) + bit);
            while (staged_p_idx < staged_parents_.size() &&
                   staged_parents_[staged_p_idx].slot < committed_slot) {
                const auto& st = staged_parents_[staged_p_idx++];
                if (st.framed_size != 0U &&
                    !emit_parent_framed(
                        Bytes{staged_parents_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            }
            if (staged_p_idx < staged_parents_.size() &&
                staged_parents_[staged_p_idx].slot == committed_slot) {
                const auto& st = staged_parents_[staged_p_idx++];
                if (st.framed_size != 0U &&
                    !emit_parent_framed(
                        Bytes{staged_parents_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            } else {
                const std::uint16_t flen = parent_framed_sizes_[committed_slot];
                if (!emit_parent_framed(
                        Bytes{parent_framed_pool_.data() +
                                  static_cast<std::size_t>(committed_slot) * kMaxFramedParentSlotBytes,
                              flen})) {
                    return false;
                }
            }
            word &= (word - 1ULL);
        }
    }
    while (staged_p_idx < staged_parents_.size()) {
        const auto& st = staged_parents_[staged_p_idx++];
        if (st.framed_size != 0U &&
            !emit_parent_framed(Bytes{staged_parents_arena_.data() + st.offset, st.framed_size})) {
            return false;
        }
    }

    const std::uint32_t proj_archived_count = committed_archived_count_ + staged_archived_appended_;
    if (!append_u64_noalloc(destination, proj_archived_count)) return false;
    {
        Bytes cur = archived_packed_stream_;
        for (std::uint32_t i = 0; i < committed_archived_count_; ++i) {
            if (!unpack_framed16_noalloc(cur, destination)) return false;
        }
        if (!cur.empty()) return false;
        Bytes staged_cur = staged_archived_arena_;
        for (std::uint16_t i = 0; i < staged_archived_appended_; ++i) {
            if (!unpack_framed16_noalloc(staged_cur, destination)) return false;
        }
        if (!staged_cur.empty()) return false;
    }

    const std::uint32_t proj_completed_count = committed_completed_count_ + staged_completed_appended_;
    if (!append_u64_noalloc(destination, proj_completed_count)) return false;
    {
        Bytes cur = completed_packed_stream_;
        for (std::uint32_t i = 0; i < committed_completed_count_; ++i) {
            if (!unpack_framed16_noalloc(cur, destination)) return false;
        }
        if (!cur.empty()) return false;
        Bytes staged_cur = staged_completed_arena_;
        for (std::uint16_t i = 0; i < staged_completed_appended_; ++i) {
            if (!unpack_framed16_noalloc(staged_cur, destination)) return false;
        }
        if (!staged_cur.empty()) return false;
    }

    if (!append_u64_noalloc(destination, exec_table_capacity_) ||
        !append_u64_noalloc(destination, projected_occupied_execs_)) {
        return false;
    }
    std::size_t staged_e_idx = 0U;
    auto emit_exec_framed = [&](Bytes framed) noexcept {
        return unpack_framed16_noalloc(framed, destination) && framed.empty();
    };
    for (std::size_t word_idx = 0U; word_idx < exec_occupancy_bits_.size(); ++word_idx) {
        std::uint64_t word = exec_occupancy_bits_[word_idx];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const auto committed_slot = static_cast<std::uint32_t>((word_idx << 6U) + bit);
            while (staged_e_idx < staged_execs_.size() &&
                   staged_execs_[staged_e_idx].slot < committed_slot) {
                const auto& st = staged_execs_[staged_e_idx++];
                if (st.framed_size != 0U &&
                    !emit_exec_framed(
                        Bytes{staged_execs_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            }
            if (staged_e_idx < staged_execs_.size() &&
                staged_execs_[staged_e_idx].slot == committed_slot) {
                const auto& st = staged_execs_[staged_e_idx++];
                if (st.framed_size != 0U &&
                    !emit_exec_framed(
                        Bytes{staged_execs_arena_.data() + st.offset, st.framed_size})) {
                    return false;
                }
            } else {
                const std::uint32_t pool_idx = exec_slot_to_pool_[committed_slot];
                const std::uint16_t flen = exec_framed_sizes_[pool_idx];
                if (!emit_exec_framed(
                        Bytes{exec_framed_pool_.data() +
                                  static_cast<std::size_t>(pool_idx) * kMaxFramedExecutionSlotBytes,
                              flen})) {
                    return false;
                }
            }
            word &= (word - 1ULL);
        }
    }
    while (staged_e_idx < staged_execs_.size()) {
        const auto& st = staged_execs_[staged_e_idx++];
        if (st.framed_size != 0U &&
            !emit_exec_framed(Bytes{staged_execs_arena_.data() + st.offset, st.framed_size})) {
            return false;
        }
    }

    const Bytes risk_raw = staged_account_risk_changed_
        ? Bytes{staged_account_risk_raw_}
        : Bytes{committed_account_risk_raw_};
    if (!append_raw_noalloc(destination, risk_raw)) return false;
    if (destination.size() != projected_raw_sxrs_bytes_) {
        destination.clear();
        return false;
    }

    const auto core_len =
        static_cast<std::uint32_t>(destination.size() - (staged_prefix_len_ + 4U));
    support::put_be32(destination.data() + staged_prefix_len_, core_len);
    return true;
}

bool IncrementalStateTracker::materialize_committed_sxrs(
    std::vector<std::byte>& destination) const noexcept {
    destination.clear();
    if (!has_committed_) return false;
    const std::size_t expected_raw =
        committed_head_.size() +
        16U + total_parent_raw_bytes_ +
        8U + total_archived_raw_bytes_ +
        8U + total_completed_raw_bytes_ +
        16U + total_exec_raw_bytes_ +
        committed_account_risk_raw_.size();
    if (destination.capacity() < expected_raw ||
        expected_raw - (committed_prefix_len_ + 4U) > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }

    if (!append_raw_noalloc(destination, committed_head_)) return false;
    if (!append_u64_noalloc(destination, parent_capacity_) ||
        !append_u64_noalloc(destination, committed_non_empty_parents_)) {
        return false;
    }
    for (std::size_t word_idx = 0U; word_idx < parent_occupancy_bits_.size(); ++word_idx) {
        std::uint64_t word = parent_occupancy_bits_[word_idx];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const auto slot = static_cast<std::uint32_t>((word_idx << 6U) + bit);
            Bytes cur{
                parent_framed_pool_.data() +
                    static_cast<std::size_t>(slot) * kMaxFramedParentSlotBytes,
                parent_framed_sizes_[slot]};
            if (!unpack_framed16_noalloc(cur, destination) || !cur.empty()) return false;
            word &= (word - 1ULL);
        }
    }

    if (!append_u64_noalloc(destination, committed_archived_count_)) return false;
    {
        Bytes cur = archived_packed_stream_;
        for (std::uint32_t i = 0; i < committed_archived_count_; ++i) {
            if (!unpack_framed16_noalloc(cur, destination)) return false;
        }
        if (!cur.empty()) return false;
    }

    if (!append_u64_noalloc(destination, committed_completed_count_)) return false;
    {
        Bytes cur = completed_packed_stream_;
        for (std::uint32_t i = 0; i < committed_completed_count_; ++i) {
            if (!unpack_framed16_noalloc(cur, destination)) return false;
        }
        if (!cur.empty()) return false;
    }

    if (!append_u64_noalloc(destination, exec_table_capacity_) ||
        !append_u64_noalloc(destination, committed_occupied_execs_)) {
        return false;
    }
    for (std::size_t word_idx = 0U; word_idx < exec_occupancy_bits_.size(); ++word_idx) {
        std::uint64_t word = exec_occupancy_bits_[word_idx];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const auto slot = static_cast<std::uint32_t>((word_idx << 6U) + bit);
            const std::uint32_t pool_idx = exec_slot_to_pool_[slot];
            Bytes cur{
                exec_framed_pool_.data() +
                    static_cast<std::size_t>(pool_idx) * kMaxFramedExecutionSlotBytes,
                exec_framed_sizes_[pool_idx]};
            if (!unpack_framed16_noalloc(cur, destination) || !cur.empty()) return false;
            word &= (word - 1ULL);
        }
    }

    if (!append_raw_noalloc(destination, committed_account_risk_raw_)) return false;
    if (destination.size() != expected_raw) {
        destination.clear();
        return false;
    }
    const auto core_len =
        static_cast<std::uint32_t>(destination.size() - (committed_prefix_len_ + 4U));
    support::put_be32(destination.data() + committed_prefix_len_, core_len);
    return true;
}

void IncrementalStateTracker::commit_stage() noexcept {
    if (!stage_active_ || !stage_valid_) return;
    committed_head_.swap(staged_head_);
    committed_head_framed_.swap(staged_head_framed_);
    committed_prefix_len_ = staged_prefix_len_;
    committed_head_crc_ = staged_head_crc_;

    for (const auto& edit : staged_parents_) {
        parent_raw_sizes_[edit.slot] = edit.raw_size;
        parent_framed_sizes_[edit.slot] = edit.framed_size;
        const std::uint64_t mask = std::uint64_t{1U} << (edit.slot & 63U);
        if (edit.framed_size != 0U) {
            std::memcpy(
                parent_framed_pool_.data() +
                    static_cast<std::size_t>(edit.slot) * kMaxFramedParentSlotBytes,
                staged_parents_arena_.data() + edit.offset,
                edit.framed_size);
            parent_occupancy_bits_[edit.slot >> 6U] |= mask;
        } else {
            parent_occupancy_bits_[edit.slot >> 6U] &= ~mask;
        }
    }
    committed_non_empty_parents_ = projected_non_empty_parents_;
    total_parent_raw_bytes_ = projected_parent_raw_bytes_;
    total_parent_framed_bytes_ = projected_parent_framed_bytes_;

    if (staged_archived_appended_ != 0U) {
        archived_packed_stream_.insert(
            archived_packed_stream_.end(),
            staged_archived_arena_.begin(),
            staged_archived_arena_.end());
        committed_archived_count_ += staged_archived_appended_;
        total_archived_raw_bytes_ += staged_archived_raw_bytes_;
    }

    if (staged_completed_appended_ != 0U) {
        completed_packed_stream_.insert(
            completed_packed_stream_.end(),
            staged_completed_arena_.begin(),
            staged_completed_arena_.end());
        committed_completed_count_ += staged_completed_appended_;
        total_completed_raw_bytes_ += staged_completed_raw_bytes_;
    }

    for (const auto& edit : staged_execs_) {
        std::uint32_t pool_idx = exec_slot_to_pool_[edit.slot];
        if (pool_idx == std::numeric_limits<std::uint32_t>::max() && edit.framed_size != 0U) {
            pool_idx = next_exec_pool_index_++;
            exec_slot_to_pool_[edit.slot] = pool_idx;
        }
        if (pool_idx != std::numeric_limits<std::uint32_t>::max()) {
            exec_raw_sizes_[pool_idx] = edit.raw_size;
            exec_framed_sizes_[pool_idx] = edit.framed_size;
            const std::uint64_t mask = std::uint64_t{1U} << (edit.slot & 63U);
            if (edit.framed_size != 0U) {
                std::memcpy(
                    exec_framed_pool_.data() +
                        static_cast<std::size_t>(pool_idx) * kMaxFramedExecutionSlotBytes,
                    staged_execs_arena_.data() + edit.offset,
                    edit.framed_size);
                exec_occupancy_bits_[edit.slot >> 6U] |= mask;
            } else {
                exec_occupancy_bits_[edit.slot >> 6U] &= ~mask;
            }
        }
    }
    committed_occupied_execs_ = projected_occupied_execs_;
    total_exec_raw_bytes_ = projected_exec_raw_bytes_;
    total_exec_framed_bytes_ = projected_exec_framed_bytes_;

    if (staged_account_risk_changed_) {
        committed_account_risk_raw_.swap(staged_account_risk_raw_);
        committed_account_risk_framed_.swap(staged_account_risk_framed_);
    }

    stage_active_ = false;
    stage_valid_ = false;
    has_committed_ = true;
}

void IncrementalStateTracker::discard_stage() noexcept {
    stage_active_ = false;
    stage_valid_ = false;
}

} // namespace sorx::persistence
