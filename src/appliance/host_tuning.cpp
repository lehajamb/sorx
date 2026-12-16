#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "sorx/appliance/host_tuning.hpp"

#include <system_error>

#if defined(__linux__)
#include <cerrno>
#include <sched.h>
#include <sys/socket.h>
#endif

namespace sorx::appliance {

HostTuningOutcome apply_current_thread_cpu_affinity(
    const std::optional<std::uint32_t> cpu) noexcept {
    HostTuningOutcome outcome;
    if (!cpu.has_value()) {
        outcome.disposition = HostTuningDisposition::NotRequested;
        return outcome;
    }
    outcome.requested_value = *cpu;

#if defined(__linux__)
    if (*cpu >= static_cast<std::uint32_t>(CPU_SETSIZE)) {
        outcome.disposition = HostTuningDisposition::Degraded;
        outcome.error_code = EINVAL;
        outcome.detail = "requested CPU exceeds CPU_SETSIZE";
        return outcome;
    }
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(static_cast<int>(*cpu), &mask);
    if (::sched_setaffinity(0, sizeof(mask), &mask) == 0) {
        outcome.disposition = HostTuningDisposition::Applied;
        outcome.detail = "pinned thread via sched_setaffinity";
        return outcome;
    }
    const int err = errno;
    outcome.disposition = HostTuningDisposition::Degraded;
    outcome.error_code = err;
    try {
        outcome.detail =
            "sched_setaffinity degraded: " +
            std::system_category().message(err);
    } catch (...) {
    }
    return outcome;
#else
    outcome.disposition = HostTuningDisposition::UnsupportedPlatform;
    try {
        outcome.detail = "Linux CPU affinity unsupported on this host OS";
    } catch (...) {
    }
    return outcome;
#endif
}

HostTuningOutcome apply_socket_busy_poll(
    const std::intptr_t native_socket_handle,
    const std::optional<std::uint32_t> busy_poll_us) noexcept {
    HostTuningOutcome outcome;
    if (!busy_poll_us.has_value() || *busy_poll_us == 0U) {
        outcome.disposition = HostTuningDisposition::NotRequested;
        return outcome;
    }
    outcome.requested_value = *busy_poll_us;

#if defined(__linux__) && defined(SO_BUSY_POLL)
    const int fd = static_cast<int>(native_socket_handle);
    if (fd < 0) {
        outcome.disposition = HostTuningDisposition::Degraded;
        outcome.error_code = EBADF;
        outcome.detail = "invalid socket descriptor for SO_BUSY_POLL";
        return outcome;
    }
    const int microseconds = static_cast<int>(*busy_poll_us);
    if (::setsockopt(
            fd,
            SOL_SOCKET,
            SO_BUSY_POLL,
            &microseconds,
            static_cast<socklen_t>(sizeof(microseconds))) == 0) {
        outcome.disposition = HostTuningDisposition::Applied;
        outcome.detail = "applied SO_BUSY_POLL";
        return outcome;
    }
    const int err = errno;
    outcome.disposition = HostTuningDisposition::Degraded;
    outcome.error_code = err;
    try {
        outcome.detail =
            "SO_BUSY_POLL degraded: " + std::system_category().message(err);
    } catch (...) {
    }
    return outcome;
#else
    static_cast<void>(native_socket_handle);
    outcome.disposition = HostTuningDisposition::UnsupportedPlatform;
    try {
        outcome.detail = "Linux SO_BUSY_POLL unsupported on this host OS";
    } catch (...) {
    }
    return outcome;
#endif
}

}  // namespace sorx::appliance
