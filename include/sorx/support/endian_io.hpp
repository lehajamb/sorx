#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sorx::support {

[[nodiscard]] constexpr std::byte to_byte(const std::uint8_t value) noexcept {
    return static_cast<std::byte>(value);
}

[[nodiscard]] constexpr std::uint8_t to_u8(const std::byte value) noexcept {
    return std::to_integer<std::uint8_t>(value);
}

constexpr void put_be16(
    std::byte* const destination,
    const std::uint16_t value) noexcept {
    destination[0] = static_cast<std::byte>((value >> 8U) & 0xffU);
    destination[1] = static_cast<std::byte>(value & 0xffU);
}

constexpr void put_be32(
    std::byte* const destination,
    const std::uint32_t value) noexcept {
    destination[0] = static_cast<std::byte>((value >> 24U) & 0xffU);
    destination[1] = static_cast<std::byte>((value >> 16U) & 0xffU);
    destination[2] = static_cast<std::byte>((value >> 8U) & 0xffU);
    destination[3] = static_cast<std::byte>(value & 0xffU);
}

constexpr void put_be64(
    std::byte* const destination,
    const std::uint64_t value) noexcept {
    for (std::size_t index = 0U; index < 8U; ++index) {
        const auto shift = static_cast<unsigned>((7U - index) * 8U);
        destination[index] = static_cast<std::byte>((value >> shift) & 0xffU);
    }
}

[[nodiscard]] constexpr std::uint16_t get_be16(
    const std::byte* const source) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(to_u8(source[0])) << 8U) |
        static_cast<std::uint16_t>(to_u8(source[1])));
}

[[nodiscard]] constexpr std::uint32_t get_be32(
    const std::byte* const source) noexcept {
    return (static_cast<std::uint32_t>(to_u8(source[0])) << 24U) |
           (static_cast<std::uint32_t>(to_u8(source[1])) << 16U) |
           (static_cast<std::uint32_t>(to_u8(source[2])) << 8U) |
           static_cast<std::uint32_t>(to_u8(source[3]));
}

[[nodiscard]] constexpr std::uint64_t get_be64(
    const std::byte* const source) noexcept {
    std::uint64_t result = 0U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        result = (result << 8U) | static_cast<std::uint64_t>(to_u8(source[index]));
    }
    return result;
}

// Allocation-free big-endian writer over a caller-supplied mutable byte span.
class SpanWriter final {
public:
    explicit constexpr SpanWriter(const std::span<std::byte> bytes) noexcept
        : bytes_(bytes) {}

    [[nodiscard]] constexpr bool u8(const std::uint8_t value) noexcept {
        if (remaining() < 1U) {
            return false;
        }
        bytes_[offset_++] = static_cast<std::byte>(value);
        return true;
    }

    [[nodiscard]] constexpr bool boolean(const bool value) noexcept {
        return u8(value ? 1U : 0U);
    }

    [[nodiscard]] constexpr bool u16(const std::uint16_t value) noexcept {
        if (remaining() < 2U) {
            return false;
        }
        put_be16(bytes_.data() + offset_, value);
        offset_ += 2U;
        return true;
    }

    [[nodiscard]] constexpr bool u32(const std::uint32_t value) noexcept {
        if (remaining() < 4U) {
            return false;
        }
        put_be32(bytes_.data() + offset_, value);
        offset_ += 4U;
        return true;
    }

    [[nodiscard]] constexpr bool u64(const std::uint64_t value) noexcept {
        if (remaining() < 8U) {
            return false;
        }
        put_be64(bytes_.data() + offset_, value);
        offset_ += 8U;
        return true;
    }

    [[nodiscard]] constexpr bool i64(const std::int64_t value) noexcept {
        return u64(std::bit_cast<std::uint64_t>(value));
    }

    [[nodiscard]] bool bytes(const std::span<const std::byte> value) noexcept {
        if (value.size() > remaining()) {
            return false;
        }
        std::copy(
            value.begin(),
            value.end(),
            bytes_.begin() + static_cast<std::ptrdiff_t>(offset_));
        offset_ += value.size();
        return true;
    }

    [[nodiscard]] constexpr std::size_t position() const noexcept {
        return offset_;
    }

    [[nodiscard]] constexpr std::size_t remaining() const noexcept {
        return bytes_.size() - offset_;
    }

    [[nodiscard]] constexpr std::span<const std::byte> written() const noexcept {
        return bytes_.subspan(0U, offset_);
    }

private:
    std::span<std::byte> bytes_;
    std::size_t offset_{0U};
};

// Allocation-free big-endian reader over an immutable byte span.
class SpanReader final {
public:
    explicit constexpr SpanReader(
        const std::span<const std::byte> bytes) noexcept
        : bytes_(bytes) {}

    [[nodiscard]] constexpr bool u8(std::uint8_t& output) noexcept {
        if (remaining() < 1U) {
            return false;
        }
        output = to_u8(bytes_[offset_++]);
        return true;
    }

    [[nodiscard]] constexpr bool boolean(bool& output) noexcept {
        std::uint8_t raw = 0U;
        if (!u8(raw) || raw > 1U) {
            return false;
        }
        output = raw != 0U;
        return true;
    }

    [[nodiscard]] constexpr bool u16(std::uint16_t& output) noexcept {
        if (remaining() < 2U) {
            return false;
        }
        output = get_be16(bytes_.data() + offset_);
        offset_ += 2U;
        return true;
    }

    [[nodiscard]] constexpr bool u32(std::uint32_t& output) noexcept {
        if (remaining() < 4U) {
            return false;
        }
        output = get_be32(bytes_.data() + offset_);
        offset_ += 4U;
        return true;
    }

    [[nodiscard]] constexpr bool u64(std::uint64_t& output) noexcept {
        if (remaining() < 8U) {
            return false;
        }
        output = get_be64(bytes_.data() + offset_);
        offset_ += 8U;
        return true;
    }

    [[nodiscard]] constexpr bool i64(std::int64_t& output) noexcept {
        std::uint64_t raw = 0U;
        if (!u64(raw)) {
            return false;
        }
        output = std::bit_cast<std::int64_t>(raw);
        return true;
    }

    [[nodiscard]] constexpr bool bytes(
        const std::size_t size,
        std::span<const std::byte>& output) noexcept {
        if (size > remaining()) {
            return false;
        }
        output = bytes_.subspan(offset_, size);
        offset_ += size;
        return true;
    }

    [[nodiscard]] constexpr bool skip(const std::size_t size) noexcept {
        if (size > remaining()) {
            return false;
        }
        offset_ += size;
        return true;
    }

    [[nodiscard]] constexpr bool done() const noexcept {
        return offset_ == bytes_.size();
    }

    [[nodiscard]] constexpr std::size_t position() const noexcept {
        return offset_;
    }

    [[nodiscard]] constexpr std::size_t remaining() const noexcept {
        return bytes_.size() - offset_;
    }

private:
    std::span<const std::byte> bytes_;
    std::size_t offset_{0U};
};

// Fixed-capacity inline big-endian writer with sticky overflow tracking for
// hot-path durable record construction.
template <std::size_t Capacity>
class FixedBufferWriter final {
public:
    constexpr void clear() noexcept {
        size_ = 0U;
        valid_ = true;
    }

    [[nodiscard]] constexpr bool put_u8(const std::uint8_t value) noexcept {
        return put_byte(static_cast<std::byte>(value));
    }

    [[nodiscard]] constexpr bool put_bool(const bool value) noexcept {
        return put_u8(value ? 1U : 0U);
    }

    [[nodiscard]] constexpr bool put_u16(const std::uint16_t value) noexcept {
        if (!valid_ || Capacity - size_ < 2U) {
            valid_ = false;
            return false;
        }
        put_be16(storage_.data() + size_, value);
        size_ += 2U;
        return true;
    }

    [[nodiscard]] constexpr bool put_u32(const std::uint32_t value) noexcept {
        if (!valid_ || Capacity - size_ < 4U) {
            valid_ = false;
            return false;
        }
        put_be32(storage_.data() + size_, value);
        size_ += 4U;
        return true;
    }

    [[nodiscard]] constexpr bool put_u64(const std::uint64_t value) noexcept {
        if (!valid_ || Capacity - size_ < 8U) {
            valid_ = false;
            return false;
        }
        put_be64(storage_.data() + size_, value);
        size_ += 8U;
        return true;
    }

    [[nodiscard]] constexpr bool put_i64(const std::int64_t value) noexcept {
        return put_u64(std::bit_cast<std::uint64_t>(value));
    }

    [[nodiscard]] bool put_bytes(
        const std::span<const std::byte> bytes) noexcept {
        if (!valid_ || bytes.size() > Capacity - size_) {
            valid_ = false;
            return false;
        }
        std::copy(
            bytes.begin(),
            bytes.end(),
            storage_.begin() + static_cast<std::ptrdiff_t>(size_));
        size_ += bytes.size();
        return true;
    }

    [[nodiscard]] constexpr std::size_t reserve_u16() noexcept {
        const std::size_t offset = size_;
        return put_u16(0U) ? offset : Capacity;
    }

    [[nodiscard]] constexpr bool patch_u16(
        const std::size_t offset,
        const std::uint16_t value) noexcept {
        if (!valid_ || offset > size_ || size_ - offset < 2U) {
            valid_ = false;
            return false;
        }
        put_be16(storage_.data() + offset, value);
        return true;
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return valid_;
    }

    [[nodiscard]] constexpr std::span<const std::byte> bytes() const noexcept {
        return {storage_.data(), size_};
    }

private:
    [[nodiscard]] constexpr bool put_byte(const std::byte value) noexcept {
        if (!valid_ || size_ == Capacity) {
            valid_ = false;
            return false;
        }
        storage_[size_++] = value;
        return true;
    }

    std::array<std::byte, Capacity> storage_{};
    std::size_t size_{0U};
    bool valid_{true};
};

// Growable std::vector<std::byte> big-endian writer for non-hot-path encoding.
class BufferWriter final {
public:
    void put_u8(const std::uint8_t value) {
        bytes_.push_back(static_cast<std::byte>(value));
    }

    void put_bool(const bool value) {
        put_u8(value ? 1U : 0U);
    }

    void put_u16(const std::uint16_t value) {
        std::array<std::byte, 2U> buf{};
        put_be16(buf.data(), value);
        put_raw(buf);
    }

    void put_u32(const std::uint32_t value) {
        std::array<std::byte, 4U> buf{};
        put_be32(buf.data(), value);
        put_raw(buf);
    }

    void put_u64(const std::uint64_t value) {
        std::array<std::byte, 8U> buf{};
        put_be64(buf.data(), value);
        put_raw(buf);
    }

    void put_i64(const std::int64_t value) {
        put_u64(std::bit_cast<std::uint64_t>(value));
    }

    void put_raw(const std::span<const std::byte> value) {
        bytes_.insert(bytes_.end(), value.begin(), value.end());
    }

    void put_raw_text(const std::string_view value) {
        const auto* const begin = reinterpret_cast<const std::byte*>(value.data());
        bytes_.insert(bytes_.end(), begin, begin + value.size());
    }

    void put_string_u64(const std::string_view value) {
        put_u64(static_cast<std::uint64_t>(value.size()));
        put_raw_text(value);
    }

    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept {
        return bytes_;
    }

    [[nodiscard]] std::vector<std::byte> take() && noexcept {
        return std::move(bytes_);
    }

private:
    std::vector<std::byte> bytes_;
};

}  // namespace sorx::support
