#pragma once

#include "sorx/support/endian_io.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace sorx::support {

class Crc32c final {
public:
    constexpr void update(const std::span<const std::byte> bytes) noexcept {
        for (const std::byte byte : bytes) {
            value_ ^= static_cast<std::uint32_t>(to_u8(byte));
            for (unsigned bit = 0U; bit < 8U; ++bit) {
                const std::uint32_t mask = 0U - (value_ & 1U);
                value_ = (value_ >> 1U) ^ (0x82f63b78U & mask);
            }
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
