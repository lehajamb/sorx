#include "state_delta.hpp"

#include "sorx/support/crc32c.hpp"
#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <cstring>

namespace sorx::persistence {
namespace {
using Bytes = std::span<const std::byte>;
constexpr std::uint32_t magic = 0x53445031U; // SDP1
constexpr std::uint32_t word_magic = 0x53575031U; // SWP1
constexpr std::uint32_t base_magic = 0x53425031U; // SBP1
constexpr std::size_t base_header_size = 12;
constexpr std::size_t header_size = 20;
constexpr std::size_t maximum_image = 64U * 1024U * 1024U;
constexpr std::size_t anchor_size = 8;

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
    bool literal(Bytes bytes) {
        return bytes.empty() || (integer(static_cast<std::uint32_t>(bytes.size()) << 1) && append(bytes));
    }
    bool zeros(std::size_t count) { return integer((static_cast<std::uint32_t>(count) << 1) | 1U); }
    bool copy(Match match) {
        return integer((static_cast<std::uint32_t>(match.length) << 1) | 1U) &&
               integer(static_cast<std::uint32_t>(match.offset));
    }
private:
    bool append(Bytes bytes) {
        if (bytes.size() > out_.capacity() - out_.size()) return false;
        out_.insert(out_.end(), bytes.begin(), bytes.end());
        return true;
    }
    bool integer(std::uint32_t value) {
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
    if (support::crc32c(decoded) != target_crc) return false;
    result.swap(decoded);
    return true;
}

} // namespace sorx::persistence
