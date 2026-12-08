#pragma once

#include "sorx/support/endian_io.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

#if defined(_M_X64) || defined(__SSE4_2__)
#include <nmmintrin.h>
#define SORX_HAS_X64_CRC32C 1
#else
#define SORX_HAS_X64_CRC32C 0
#endif

namespace sorx::support {

namespace detail {

[[nodiscard]] consteval std::array<std::uint32_t, 256U> make_crc32c_table() noexcept {
    std::array<std::uint32_t, 256U> table{};
    for (std::uint32_t i = 0U; i < 256U; ++i) {
        std::uint32_t crc = i;
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            const std::uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0x82f63b78U & mask);
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr std::array<std::uint32_t, 256U> kCrc32cTable = make_crc32c_table();

}  // namespace detail

class Crc32c final {
public:
    constexpr void update(const std::span<const std::byte> bytes) noexcept {
#if SORX_HAS_X64_CRC32C
        if (!std::is_constant_evaluated()) {
            std::uint64_t crc = value_;
            const std::byte* ptr = bytes.data();
            std::size_t remaining = bytes.size();
            while (remaining >= sizeof(std::uint64_t)) {
                std::uint64_t word = 0U;
                std::memcpy(&word, ptr, sizeof(word));
                crc = _mm_crc32_u64(crc, word);
                ptr += sizeof(std::uint64_t);
                remaining -= sizeof(std::uint64_t);
            }
            std::uint32_t crc32 = static_cast<std::uint32_t>(crc);
            while (remaining > 0U) {
                crc32 = _mm_crc32_u8(crc32, to_u8(*ptr));
                ++ptr;
                --remaining;
            }
            value_ = crc32;
            return;
        }
#endif
        for (const std::byte byte : bytes) {
            const std::uint32_t idx = (value_ ^ static_cast<std::uint32_t>(to_u8(byte))) & 0xffU;
            value_ = (value_ >> 8U) ^ detail::kCrc32cTable[idx];
        }
    }

    [[nodiscard]] constexpr std::uint32_t finish() const noexcept {
        return value_ ^ 0xffffffffU;
    }

private:
    std::uint32_t value_{0xffffffffU};
};

[[nodiscard]] constexpr std::uint32_t crc32c(
    const std::span<const std::byte> bytes) noexcept {
    Crc32c accumulator;
    accumulator.update(bytes);
    return accumulator.finish();
}

}  // namespace sorx::support
#undef SORX_HAS_X64_CRC32C
