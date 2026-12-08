#include "sorx/support/crc32c.hpp"
#include "sorx/support/endian_io.hpp"
#include "sorx/support/sha256.hpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

namespace {

void test_sha256_nist_vectors() {
    using sorx::support::sha256_hex;

    assert(
        sha256_hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    assert(
        sha256_hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(
        sha256_hex(
            "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // 56-byte boundary case (exact padding split across two blocks)
    assert(
        sha256_hex(
            "0123456789abcdef0123456789abcdef0123456789abcdef01234567") ==
        "67e4026bfbe6f1cd3f40518f324bcdf4426ae00faf5a0cddeae67a0e60ecf665");
}

void test_crc32c_vectors() {
    constexpr std::string_view digits{"123456789"};
    const auto bytes =
        std::as_bytes(std::span<const char>{digits.data(), digits.size()});
    assert(sorx::support::crc32c(bytes) == 0xe3069283U);
    assert(sorx::support::crc32c(std::span<const std::byte>{}) == 0x00000000U);
}

consteval std::array<std::byte, 135U> make_pattern_bytes() {
    std::array<std::byte, 135U> out{};
    for (std::size_t i = 0U; i < out.size(); ++i) {
        out[i] = static_cast<std::byte>((i * 73U + 19U) & 0xffU);
    }
    return out;
}

inline constexpr std::array<std::size_t, 16U> kBoundaryLengths{
    0U, 1U, 3U, 7U, 8U, 9U, 15U, 31U, 55U, 56U, 57U, 63U, 64U, 65U, 127U, 135U};

consteval std::array<std::uint32_t, kBoundaryLengths.size()> compile_time_crc32c_table() {
    constexpr auto pattern = make_pattern_bytes();
    std::array<std::uint32_t, kBoundaryLengths.size()> out{};
    for (std::size_t i = 0U; i < kBoundaryLengths.size(); ++i) {
        out[i] = sorx::support::crc32c(
            std::span<const std::byte>{pattern.data(), kBoundaryLengths[i]});
    }
    return out;
}

consteval std::array<sorx::support::Sha256Bytes, kBoundaryLengths.size()> compile_time_sha256_table() {
    constexpr auto pattern = make_pattern_bytes();
    std::array<sorx::support::Sha256Bytes, kBoundaryLengths.size()> out{};
    for (std::size_t i = 0U; i < kBoundaryLengths.size(); ++i) {
        out[i] = sorx::support::sha256(
            std::span<const std::byte>{pattern.data(), kBoundaryLengths[i]});
    }
    return out;
}

void test_constexpr_vs_runtime_hash_parity() {
    constexpr auto pattern = make_pattern_bytes();
    constexpr auto expected_crc = compile_time_crc32c_table();
    constexpr auto expected_sha = compile_time_sha256_table();

    for (std::size_t i = 0U; i < kBoundaryLengths.size(); ++i) {
        const std::size_t len = kBoundaryLengths[i];
        const std::span<const std::byte> slice{pattern.data(), len};
        assert(sorx::support::crc32c(slice) == expected_crc[i]);
        assert(sorx::support::sha256(slice) == expected_sha[i]);

        // Also verify multi-chunk unaligned streaming updates match single-shot.
        const std::size_t split = len / 3U;
        sorx::support::Crc32c crc_stream;
        crc_stream.update(slice.first(split));
        crc_stream.update(slice.subspan(split));
        assert(crc_stream.finish() == expected_crc[i]);

        sorx::support::Sha256 sha_stream;
        sha_stream.update(slice.first(split));
        sha_stream.update(slice.subspan(split));
        assert(sha_stream.finish() == expected_sha[i]);
    }
}

void test_span_and_fixed_endian_io() {
    std::array<std::byte, 25U> raw{};
    sorx::support::SpanWriter writer{raw};
    assert(writer.u8(0x7aU));
    assert(writer.boolean(true));
    assert(writer.u16(0x1234U));
    assert(writer.u32(0x89abcdefU));
    assert(writer.u64(0x0102030405060708ULL));
    assert(writer.i64(-4242424242LL));
    assert(writer.remaining() == 1U);
    assert(!writer.u16(0xffffU));
    assert(writer.u8(0xfeU));
    assert(writer.remaining() == 0U);

    sorx::support::SpanReader reader{raw};
    std::uint8_t v8 = 0U;
    bool vb = false;
    std::uint16_t v16 = 0U;
    std::uint32_t v32 = 0U;
    std::uint64_t v64 = 0U;
    std::int64_t vi64 = 0;
    std::uint8_t tail = 0U;

    assert(reader.u8(v8) && v8 == 0x7aU);
    assert(reader.boolean(vb) && vb);
    assert(reader.u16(v16) && v16 == 0x1234U);
    assert(reader.u32(v32) && v32 == 0x89abcdefU);
    assert(reader.u64(v64) && v64 == 0x0102030405060708ULL);
    assert(reader.i64(vi64) && vi64 == -4242424242LL);
    assert(reader.u8(tail) && tail == 0xfeU);
    assert(reader.done());
    assert(!reader.u8(tail));

    // Invalid boolean (> 1) fails closed.
    raw[1] = std::byte{2U};
    sorx::support::SpanReader bad_bool{raw};
    assert(bad_bool.u8(v8));
    assert(!bad_bool.boolean(vb));

    // FixedBufferWriter sticky overflow and patch_u16.
    sorx::support::FixedBufferWriter<8U> fixed;
    const std::size_t len_pos = fixed.reserve_u16();
    assert(len_pos == 0U);
    assert(fixed.put_u32(0xdeadbeefU));
    assert(fixed.patch_u16(len_pos, 4U));
    assert(fixed.valid());
    assert(fixed.bytes().size() == 6U);
    assert(!fixed.put_u32(1U));
    assert(!fixed.valid());
}

}  // namespace

int main() {
    test_sha256_nist_vectors();
    test_crc32c_vectors();
    test_constexpr_vs_runtime_hash_parity();
    test_span_and_fixed_endian_io();
    return 0;
}
