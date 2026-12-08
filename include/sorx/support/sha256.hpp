#pragma once

#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#if defined(_M_X64) && defined(_MSC_VER)
#include <immintrin.h>
#include <intrin.h>
#define SORX_HAS_X64_SHANI_INTRINSICS 1
#else
#define SORX_HAS_X64_SHANI_INTRINSICS 0
#endif

namespace sorx::support {

using Sha256Bytes = std::array<std::byte, 32U>;
using Sha256U8 = std::array<std::uint8_t, 32U>;

namespace detail {

inline constexpr std::array<std::uint32_t, 64U> kSha256Constants{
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

#if SORX_HAS_X64_SHANI_INTRINSICS
[[nodiscard]] inline bool cpu_supports_sha_ni() noexcept {
    static int cached = 0;
    const int state = cached;
    if (state != 0) {
        return state > 0;
    }
    int regs[4]{};
    __cpuid(regs, 0);
    bool supported = false;
    if (regs[0] >= 7) {
        __cpuidex(regs, 7, 0);
        // EBX bit 29 = SHA-NI, ECX bit 0 (leaf 1) / SSSE3 + SSE4.1 always present with SHA-NI
        supported = (regs[1] & (1 << 29)) != 0;
    }
    cached = supported ? 1 : -1;
    return supported;
}

inline void sha256_transform_shani(
    std::array<std::uint32_t, 8U>& state,
    const std::byte* block_ptr) noexcept {
    const __m128i shuf_mask = _mm_set_epi8(
        12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);

    __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data()));
    __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state.data() + 4U));

    tmp = _mm_shuffle_epi32(tmp, 0xB1);
    state1 = _mm_shuffle_epi32(state1, 0x1B);
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);

    const __m128i abef_save = state0;
    const __m128i cdgh_save = state1;

    const auto load_k = [](const std::size_t base) noexcept {
        return _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(kSha256Constants.data() + base));
    };
    const auto rounds4 = [&](__m128i msg, const std::size_t k_base) noexcept {
        __m128i msg_tmp = _mm_add_epi32(msg, load_k(k_base));
        state1 = _mm_sha256rnds2_epu32(state1, state0, msg_tmp);
        msg_tmp = _mm_shuffle_epi32(msg_tmp, 0x0E);
        state0 = _mm_sha256rnds2_epu32(state0, state1, msg_tmp);
    };

    __m128i msg0 = _mm_shuffle_epi8(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block_ptr)), shuf_mask);
    rounds4(msg0, 0U);

    __m128i msg1 = _mm_shuffle_epi8(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block_ptr + 16U)), shuf_mask);
    rounds4(msg1, 4U);
    msg0 = _mm_sha256msg1_epu32(msg0, msg1);

    __m128i msg2 = _mm_shuffle_epi8(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block_ptr + 32U)), shuf_mask);
    rounds4(msg2, 8U);
    msg1 = _mm_sha256msg1_epu32(msg1, msg2);

    __m128i msg3 = _mm_shuffle_epi8(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block_ptr + 48U)), shuf_mask);
    rounds4(msg3, 12U);
    msg0 = _mm_add_epi32(msg0, _mm_alignr_epi8(msg3, msg2, 4));
    msg0 = _mm_sha256msg2_epu32(msg0, msg3);
    msg2 = _mm_sha256msg1_epu32(msg2, msg3);

    rounds4(msg0, 16U);
    msg1 = _mm_add_epi32(msg1, _mm_alignr_epi8(msg0, msg3, 4));
    msg1 = _mm_sha256msg2_epu32(msg1, msg0);
    msg3 = _mm_sha256msg1_epu32(msg3, msg0);

    rounds4(msg1, 20U);
    msg2 = _mm_add_epi32(msg2, _mm_alignr_epi8(msg1, msg0, 4));
    msg2 = _mm_sha256msg2_epu32(msg2, msg1);
    msg0 = _mm_sha256msg1_epu32(msg0, msg1);

    rounds4(msg2, 24U);
    msg3 = _mm_add_epi32(msg3, _mm_alignr_epi8(msg2, msg1, 4));
    msg3 = _mm_sha256msg2_epu32(msg3, msg2);
    msg1 = _mm_sha256msg1_epu32(msg1, msg2);

    rounds4(msg3, 28U);
    msg0 = _mm_add_epi32(msg0, _mm_alignr_epi8(msg3, msg2, 4));
    msg0 = _mm_sha256msg2_epu32(msg0, msg3);
    msg2 = _mm_sha256msg1_epu32(msg2, msg3);

    rounds4(msg0, 32U);
    msg1 = _mm_add_epi32(msg1, _mm_alignr_epi8(msg0, msg3, 4));
    msg1 = _mm_sha256msg2_epu32(msg1, msg0);
    msg3 = _mm_sha256msg1_epu32(msg3, msg0);

    rounds4(msg1, 36U);
    msg2 = _mm_add_epi32(msg2, _mm_alignr_epi8(msg1, msg0, 4));
    msg2 = _mm_sha256msg2_epu32(msg2, msg1);
    msg0 = _mm_sha256msg1_epu32(msg0, msg1);

    rounds4(msg2, 40U);
    msg3 = _mm_add_epi32(msg3, _mm_alignr_epi8(msg2, msg1, 4));
    msg3 = _mm_sha256msg2_epu32(msg3, msg2);
    msg1 = _mm_sha256msg1_epu32(msg1, msg2);

    rounds4(msg3, 44U);
    msg0 = _mm_add_epi32(msg0, _mm_alignr_epi8(msg3, msg2, 4));
    msg0 = _mm_sha256msg2_epu32(msg0, msg3);
    msg2 = _mm_sha256msg1_epu32(msg2, msg3);

    rounds4(msg0, 48U);
    msg1 = _mm_add_epi32(msg1, _mm_alignr_epi8(msg0, msg3, 4));
    msg1 = _mm_sha256msg2_epu32(msg1, msg0);
    msg3 = _mm_sha256msg1_epu32(msg3, msg0);

    rounds4(msg1, 52U);
    msg2 = _mm_add_epi32(msg2, _mm_alignr_epi8(msg1, msg0, 4));
    msg2 = _mm_sha256msg2_epu32(msg2, msg1);

    rounds4(msg2, 56U);
    msg3 = _mm_add_epi32(msg3, _mm_alignr_epi8(msg2, msg1, 4));
    msg3 = _mm_sha256msg2_epu32(msg3, msg2);

    rounds4(msg3, 60U);

    state0 = _mm_add_epi32(state0, abef_save);
    state1 = _mm_add_epi32(state1, cdgh_save);

    tmp = _mm_shuffle_epi32(state0, 0x1B);
    state1 = _mm_shuffle_epi32(state1, 0xB1);
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(state.data()),
        _mm_blend_epi16(tmp, state1, 0xF0));
    _mm_storeu_si128(
        reinterpret_cast<__m128i*>(state.data() + 4U),
        _mm_alignr_epi8(state1, tmp, 8));
}
#endif

}  // namespace detail

class Sha256 final {
public:
    constexpr void update(std::span<const std::byte> bytes) noexcept {
        total_bytes_ += bytes.size();
        if (!std::is_constant_evaluated()) {
            if (block_size_ > 0U) {
                const std::size_t available = block_.size() - block_size_;
                const std::size_t copied =
                    available < bytes.size() ? available : bytes.size();
                std::memcpy(block_.data() + block_size_, bytes.data(), copied);
                block_size_ += copied;
                bytes = bytes.subspan(copied);
                if (block_size_ == block_.size()) {
                    transform_ptr(block_.data());
                    block_size_ = 0U;
                }
            }
            while (bytes.size() >= block_.size()) {
                transform_ptr(bytes.data());
                bytes = bytes.subspan(block_.size());
            }
            if (!bytes.empty()) {
                std::memcpy(block_.data(), bytes.data(), bytes.size());
                block_size_ = bytes.size();
            }
            return;
        }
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
                transform_ptr(block_.data());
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
            transform_ptr(block_.data());
            block_size_ = 0U;
        }
        for (std::size_t index = block_size_; index < 56U; ++index) {
            block_[index] = std::byte{};
        }
        put_be64(block_.data() + 56U, bit_length);
        transform_ptr(block_.data());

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
    constexpr void transform_ptr(const std::byte* block_ptr) noexcept {
#if SORX_HAS_X64_SHANI_INTRINSICS
        if (!std::is_constant_evaluated() && detail::cpu_supports_sha_ni()) {
            detail::sha256_transform_shani(state_, block_ptr);
            return;
        }
#endif
        std::array<std::uint32_t, 64U> words{};
        for (std::size_t index = 0U; index < 16U; ++index) {
            words[index] = get_be32(block_ptr + (index * 4U));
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

        const auto rnd = [](std::uint32_t ra,
                            std::uint32_t rb,
                            std::uint32_t rc,
                            std::uint32_t& rd,
                            std::uint32_t re,
                            std::uint32_t rf,
                            std::uint32_t rg,
                            std::uint32_t& rh,
                            const std::uint32_t kw) constexpr noexcept {
            const std::uint32_t sum1 =
                std::rotr(re, 6) ^ std::rotr(re, 11) ^ std::rotr(re, 25);
            const std::uint32_t choice = (re & rf) ^ ((~re) & rg);
            const std::uint32_t temp1 = rh + sum1 + choice + kw;
            const std::uint32_t sum0 =
                std::rotr(ra, 2) ^ std::rotr(ra, 13) ^ std::rotr(ra, 22);
            const std::uint32_t majority = (ra & rb) ^ (ra & rc) ^ (rb & rc);
            rd += temp1;
            rh = temp1 + sum0 + majority;
        };

        for (std::size_t index = 0U; index < 64U; index += 8U) {
            rnd(a, b, c, d, e, f, g, h, detail::kSha256Constants[index + 0U] + words[index + 0U]);
            rnd(h, a, b, c, d, e, f, g, detail::kSha256Constants[index + 1U] + words[index + 1U]);
            rnd(g, h, a, b, c, d, e, f, detail::kSha256Constants[index + 2U] + words[index + 2U]);
            rnd(f, g, h, a, b, c, d, e, detail::kSha256Constants[index + 3U] + words[index + 3U]);
            rnd(e, f, g, h, a, b, c, d, detail::kSha256Constants[index + 4U] + words[index + 4U]);
            rnd(d, e, f, g, h, a, b, c, detail::kSha256Constants[index + 5U] + words[index + 5U]);
            rnd(c, d, e, f, g, h, a, b, detail::kSha256Constants[index + 6U] + words[index + 6U]);
            rnd(b, c, d, e, f, g, h, a, detail::kSha256Constants[index + 7U] + words[index + 7U]);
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
#undef SORX_HAS_X64_SHANI_INTRINSICS
