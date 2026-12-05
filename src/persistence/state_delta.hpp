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

} // namespace sorx::persistence
