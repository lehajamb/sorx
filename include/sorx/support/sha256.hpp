#pragma once

#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace sorx::support {

using Sha256Bytes = std::array<std::byte, 32U>;
using Sha256U8 = std::array<std::uint8_t, 32U>;

class Sha256 final {
public:
    constexpr void update(std::span<const std::byte> bytes) noexcept {
        total_bytes_ += bytes.size();
        while (!bytes.empty()) {
            const std::size_t available = block_.size() - block_size_;
            const std::size_t copied =
                available < bytes.size() ? available : bytes.size();
            for (std::size_t index = 0U; index < copied; ++index) {
                block_[block_size_ + index] = bytes[index];
            }
            block_size_ += copied;
            bytes = bytes.subspan(copied);
            if (block_size_ == block_.size()) {
                transform(block_);
                block_size_ = 0U;
            }
        }
    }

    void update(const std::span<const std::uint8_t> bytes) noexcept {
        update(std::as_bytes(bytes));
    }

    void update(const std::string_view text) noexcept {
        update(std::as_bytes(std::span<const char>{text.data(), text.size()}));
    }

    [[nodiscard]] constexpr Sha256Bytes finish() noexcept {
        const std::uint64_t bit_length =
            static_cast<std::uint64_t>(total_bytes_) * 8U;
        block_[block_size_++] = std::byte{0x80U};
        if (block_size_ > 56U) {
            for (std::size_t index = block_size_; index < block_.size(); ++index) {
                block_[index] = std::byte{};
            }
            transform(block_);
            block_size_ = 0U;
        }
        for (std::size_t index = block_size_; index < 56U; ++index) {
            block_[index] = std::byte{};
        }
        put_be64(block_.data() + 56U, bit_length);
        transform(block_);

        Sha256Bytes output{};
        for (std::size_t index = 0U; index < state_.size(); ++index) {
            put_be32(output.data() + (index * 4U), state_[index]);
        }
        return output;
    }

    [[nodiscard]] constexpr Sha256U8 finish_u8() noexcept {
        const Sha256Bytes raw = finish();
        Sha256U8 output{};
        for (std::size_t index = 0U; index < raw.size(); ++index) {
            output[index] = to_u8(raw[index]);
        }
        return output;
    }

private:
    constexpr void transform(
        const std::array<std::byte, 64U>& block) noexcept {
        constexpr std::array<std::uint32_t, 64U> constants{
            0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
            0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
            0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
            0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
            0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
            0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
            0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
            0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
            0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
            0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
            0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
            0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
            0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
            0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
            0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
            0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
        };

        std::array<std::uint32_t, 64U> words{};
        for (std::size_t index = 0U; index < 16U; ++index) {
            words[index] = get_be32(block.data() + (index * 4U));
        }
        for (std::size_t index = 16U; index < words.size(); ++index) {
            const std::uint32_t s0 =
                std::rotr(words[index - 15U], 7) ^
                std::rotr(words[index - 15U], 18) ^
                (words[index - 15U] >> 3U);
            const std::uint32_t s1 =
                std::rotr(words[index - 2U], 17) ^
                std::rotr(words[index - 2U], 19) ^
                (words[index - 2U] >> 10U);
            words[index] = words[index - 16U] + s0 + words[index - 7U] + s1;
        }

        std::uint32_t a = state_[0U];
        std::uint32_t b = state_[1U];
        std::uint32_t c = state_[2U];
        std::uint32_t d = state_[3U];
        std::uint32_t e = state_[4U];
        std::uint32_t f = state_[5U];
        std::uint32_t g = state_[6U];
        std::uint32_t h = state_[7U];

        for (std::size_t index = 0U; index < words.size(); ++index) {
            const std::uint32_t sum1 =
                std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const std::uint32_t choice = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 =
                h + sum1 + choice + constants[index] + words[index];
            const std::uint32_t sum0 =
                std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = sum0 + majority;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state_[0U] += a;
        state_[1U] += b;
        state_[2U] += c;
        state_[3U] += d;
        state_[4U] += e;
        state_[5U] += f;
        state_[6U] += g;
        state_[7U] += h;
    }

    std::array<std::uint32_t, 8U> state_{
        0x6a09e667U,
        0xbb67ae85U,
        0x3c6ef372U,
        0xa54ff53aU,
        0x510e527fU,
        0x9b05688cU,
        0x1f83d9abU,
        0x5be0cd19U,
    };
    std::array<std::byte, 64U> block_{};
    std::size_t total_bytes_{0U};
    std::size_t block_size_{0U};
};

[[nodiscard]] constexpr Sha256Bytes sha256(
    const std::span<const std::byte> bytes) noexcept {
    Sha256 hasher;
    hasher.update(bytes);
    return hasher.finish();
}

[[nodiscard]] inline Sha256U8 sha256_u8(
    const std::span<const std::uint8_t> bytes) noexcept {
    Sha256 hasher;
    hasher.update(bytes);
    return hasher.finish_u8();
}

[[nodiscard]] inline std::string to_hex_lower(
    const std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string output(bytes.size() * 2U, '0');
    for (std::size_t index = 0U; index < bytes.size(); ++index) {
        const std::uint8_t value = to_u8(bytes[index]);
        output[index * 2U] = digits[(value >> 4U) & 0x0fU];
        output[index * 2U + 1U] = digits[value & 0x0fU];
    }
    return output;
}

[[nodiscard]] inline std::string to_hex_lower(
    const std::span<const std::uint8_t> bytes) {
    return to_hex_lower(std::as_bytes(bytes));
}

[[nodiscard]] inline std::string sha256_hex(const std::string_view input) {
    Sha256 hasher;
    hasher.update(input);
    const Sha256Bytes digest = hasher.finish();
    return to_hex_lower(digest);
}

}  // namespace sorx::support
