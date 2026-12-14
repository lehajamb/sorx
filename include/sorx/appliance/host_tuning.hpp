#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace sorx::appliance {

enum class HostTuningDisposition : std::uint8_t {
    NotRequested = 0U,
    Applied = 1U,
    UnsupportedPlatform = 2U,
    Degraded = 3U,
};

struct HostTuningOutcome final {
    HostTuningDisposition disposition{HostTuningDisposition::NotRequested};
    std::uint32_t requested_value{};
    int error_code{};
    std::string detail;

    [[nodiscard]] bool applied() const noexcept {
        return disposition == HostTuningDisposition::Applied;
    }

    [[nodiscard]] bool degraded() const noexcept {
        return disposition == HostTuningDisposition::UnsupportedPlatform ||
               disposition == HostTuningDisposition::Degraded;
    }
};

struct HostTuningStatus final {
    HostTuningOutcome coordinator_affinity;
    HostTuningOutcome io_affinity;
    HostTuningOutcome socket_busy_poll;
};

// Applies CPU pinning to the calling thread on Linux (sched_setaffinity) and
// degrades cleanly without throwing or aborting on Windows, non-Linux POSIX,
// or unprivileged/cpuset-restricted CI containers.
[[nodiscard]] HostTuningOutcome apply_current_thread_cpu_affinity(
    std::optional<std::uint32_t> cpu) noexcept;

// Applies SO_BUSY_POLL (microseconds) to a native socket handle on Linux and
// degrades cleanly on Windows, non-Linux POSIX, or unprivileged hosts.
[[nodiscard]] HostTuningOutcome apply_socket_busy_poll(
    std::intptr_t native_socket_handle,
    std::optional<std::uint32_t> busy_poll_us) noexcept;

}  // namespace sorx::appliance
