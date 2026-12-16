#include "sorx/appliance/sobp_server.hpp"

#include "sorx/runtime_queues.hpp"
#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace sorx::appliance {
namespace {

namespace wire = protocol::sobp_v1;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
[[nodiscard]] int last_socket_error() noexcept { return WSAGetLastError(); }
void close_socket(const NativeSocket s) noexcept {
    if (s != kInvalidSocket) {
        (void)::closesocket(s);
    }
}
void shutdown_socket(const NativeSocket s) noexcept {
    if (s != kInvalidSocket) {
        (void)::shutdown(s, SD_BOTH);
    }
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
[[nodiscard]] int last_socket_error() noexcept { return errno; }
void close_socket(const NativeSocket s) noexcept {
    if (s >= 0) {
        (void)::close(s);
    }
}
void shutdown_socket(const NativeSocket s) noexcept {
    if (s >= 0) {
        (void)::shutdown(s, SHUT_RDWR);
    }
}
#endif

class WinsockGuard final {
public:
    WinsockGuard() {
#ifdef _WIN32
        WSADATA data{};
        const int rc = ::WSAStartup(MAKEWORD(2, 2), &data);
        if (rc != 0) {
            throw SobpTransportError(
                "WSAStartup failed with code " + std::to_string(rc));
        }
#endif
    }
    ~WinsockGuard() {
#ifdef _WIN32
        (void)::WSACleanup();
#endif
    }
    WinsockGuard(const WinsockGuard&) = delete;
    WinsockGuard& operator=(const WinsockGuard&) = delete;
};

[[nodiscard]] std::uint64_t monotonic_now_ns() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return ns > 0 ? static_cast<std::uint64_t>(ns) : 1U;
}

struct ParsedEndpoint final {
    std::string host;
    std::uint16_t port{};
};

[[nodiscard]] ParsedEndpoint parse_endpoint(const std::string_view text) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos || colon == 0U ||
        colon + 1U >= text.size()) {
        throw SobpTransportError("invalid SOBP endpoint: " + std::string{text});
    }
    const auto port_text = text.substr(colon + 1U);
    std::uint32_t port = 0U;
    const auto parsed = std::from_chars(
        port_text.data(), port_text.data() + port_text.size(), port);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != port_text.data() + port_text.size() || port > 65'535U) {
        throw SobpTransportError("invalid SOBP port: " + std::string{text});
    }
    std::string host{text.substr(0U, colon)};
    if (host == "localhost") {
        host = "127.0.0.1";
    }
    return ParsedEndpoint{std::move(host), static_cast<std::uint16_t>(port)};
}

void configure_tcp_socket(
    const NativeSocket s,
    const std::chrono::milliseconds timeout) noexcept {
    const auto ms = std::max<long long>(1LL, timeout.count());
#ifdef _WIN32
    const DWORD value = static_cast<DWORD>(ms);
    (void)::setsockopt(
        s,
        SOL_SOCKET,
        SO_RCVTIMEO,
        reinterpret_cast<const char*>(&value),
        sizeof(value));
    (void)::setsockopt(
        s,
        SOL_SOCKET,
        SO_SNDTIMEO,
        reinterpret_cast<const char*>(&value),
        sizeof(value));
#else
    timeval tv{};
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1'000LL);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1'000LL) * 1'000LL);
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    int nodelay = 1;
    (void)::setsockopt(
        s,
        IPPROTO_TCP,
        TCP_NODELAY,
        reinterpret_cast<const char*>(&nodelay),
        sizeof(nodelay));
}

[[nodiscard]] bool wait_readable(
    const NativeSocket s,
    const std::chrono::milliseconds wait_timeout) noexcept {
    if (s == kInvalidSocket) {
        return false;
    }
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(s, &read_set);
    const auto us = std::max<long long>(
        0LL,
        std::chrono::duration_cast<std::chrono::microseconds>(wait_timeout)
            .count());
    timeval tv{};
    tv.tv_sec = static_cast<long>(us / 1'000'000LL);
    tv.tv_usec = static_cast<long>(us % 1'000'000LL);
#ifdef _WIN32
    const int ready = ::select(0, &read_set, nullptr, nullptr, &tv);
#else
    const int ready = ::select(s + 1, &read_set, nullptr, nullptr, &tv);
#endif
    return ready > 0;
}

[[nodiscard]] bool send_all(
    const NativeSocket s,
    const std::span<const std::byte> bytes) noexcept {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto chunk = std::min<std::size_t>(bytes.size() - offset, 16'384U);
#ifdef _WIN32
        const int sent = ::send(
            s,
            reinterpret_cast<const char*>(bytes.data() + offset),
            static_cast<int>(chunk),
            0);
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        const auto sent = ::send(
            s,
            reinterpret_cast<const char*>(bytes.data() + offset),
            chunk,
            flags);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (sent <= 0) {
            return false;
        }
        offset += static_cast<std::size_t>(sent);
    }
    return true;
}

[[nodiscard]] bool recv_exact(
    const NativeSocket s,
    const std::span<std::byte> destination) noexcept {
    std::size_t offset = 0U;
    while (offset < destination.size()) {
        const auto chunk =
            std::min<std::size_t>(destination.size() - offset, 16'384U);
#ifdef _WIN32
        const int got = ::recv(
            s,
            reinterpret_cast<char*>(destination.data() + offset),
            static_cast<int>(chunk),
            0);
#else
        const auto got = ::recv(
            s,
            reinterpret_cast<char*>(destination.data() + offset),
            chunk,
            0);
        if (got < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (got <= 0) {
            return false;
        }
        offset += static_cast<std::size_t>(got);
    }
    return true;
}

[[nodiscard]] bool read_sobp_frame(
    const NativeSocket s,
    std::array<std::byte, wire::maximum_frame_size>& frame_buf,
    wire::DecodeResult& decoded) noexcept {
    if (!recv_exact(
            s,
            std::span<std::byte>{frame_buf}.first(wire::header_size))) {
        return false;
    }
    // SOBP v1 header offset 12..16 holds big-endian uint32 message_size.
    const std::uint32_t total_size = support::get_be32(frame_buf.data() + 12U);
    if (total_size < wire::header_size ||
        total_size > wire::maximum_frame_size) {
        decoded = wire::DecodeResult{wire::ProtocolError::InvalidFrameSize, {}};
        return true;
    }
    const std::size_t body_bytes = total_size - wire::header_size;
    if (body_bytes > 0U &&
        !recv_exact(
            s,
            std::span<std::byte>{frame_buf}.subspan(
                wire::header_size, body_bytes))) {
        return false;
    }
    decoded = wire::decode(
        std::span<const std::byte>{frame_buf}.first(total_size));
    return true;
}

template <std::size_t Size>
void assign_truncated_text(
    wire::FixedText<Size>& out,
    const std::string_view text) noexcept {
    out.fill('\0');
    const std::size_t count = std::min(text.size(), Size);
    for (std::size_t i = 0U; i < count; ++i) {
        out[i] = text[i] == '\0' ? ' ' : text[i];
    }
    if (count == 0U) {
        out[0] = '-';
    }
}

[[nodiscard]] Side to_core_side(const wire::Side side) noexcept {
    return side == wire::Side::Sell ? Side::Sell : Side::Buy;
}

[[nodiscard]] RoutingIntent to_core_intent(
    const wire::RoutingIntent intent) noexcept {
    return intent == wire::RoutingIntent::PassiveGtc
               ? RoutingIntent::PassiveGTC
               : RoutingIntent::AggressiveIOC;
}

[[nodiscard]] wire::RejectCode map_command_error(
    const CommandError error) noexcept {
    switch (error) {
        case CommandError::None:
            return wire::RejectCode::InternalFailure;
        case CommandError::RecoveryInProgress:
        case CommandError::KillSwitchActive:
        case CommandError::RoutingDisabled:
        case CommandError::AlgorithmUnassigned:
            return wire::RejectCode::RoutingUnavailable;
        case CommandError::IngressSaturated:
            return wire::RejectCode::CreditsExhausted;
        case CommandError::InstrumentProhibited:
        case CommandError::ParentQuantityLimit:
        case CommandError::ParentNotionalLimit:
        case CommandError::PriceCollar:
        case CommandError::OpenParentLimit:
            return wire::RejectCode::RiskRejected;
        case CommandError::JournalFailure:
            return wire::RejectCode::InternalFailure;
        case CommandError::InvalidCommand:
        case CommandError::ConflictingParentId:
        case CommandError::ParentNotFound:
        case CommandError::ParentTerminal:
        case CommandError::ReplacementBelowFilled:
            return wire::RejectCode::InvalidOrder;
    }
    return wire::RejectCode::InvalidOrder;
}

[[nodiscard]] std::string_view command_error_text(
    const CommandError error) noexcept {
    switch (error) {
        case CommandError::None:
            return "accepted";
        case CommandError::InvalidCommand:
            return "invalid command";
        case CommandError::ConflictingParentId:
            return "conflicting parent order id";
        case CommandError::ParentNotFound:
            return "unknown parent order id";
        case CommandError::ParentTerminal:
            return "parent order is already terminal";
        case CommandError::ReplacementBelowFilled:
            return "replacement quantity below cumulative filled";
        case CommandError::KillSwitchActive:
            return "kill switch active";
        case CommandError::RoutingDisabled:
            return "routing disabled";
        case CommandError::InstrumentProhibited:
            return "instrument prohibited by risk";
        case CommandError::ParentQuantityLimit:
            return "parent quantity exceeds risk limit";
        case CommandError::ParentNotionalLimit:
            return "parent notional exceeds risk limit";
        case CommandError::PriceCollar:
            return "limit price violates risk collar";
        case CommandError::OpenParentLimit:
            return "maximum open parents exceeded";
        case CommandError::JournalFailure:
            return "durable journal failure";
        case CommandError::IngressSaturated:
            return "ingress capacity saturated";
        case CommandError::RecoveryInProgress:
            return "recovery in progress";
        case CommandError::AlgorithmUnassigned:
            return "instrument routing algorithm unassigned";
    }
    return "command rejected";
}

[[nodiscard]] wire::ExecutionStatus map_parent_report_status(
    const ParentReport& report) noexcept {
    switch (report.state) {
        case ParentState::Routing:
            return wire::ExecutionStatus::Pending;
        case ParentState::Active:
        case ParentState::CancelPending:
        case ParentState::ReplacePending:
            return report.cumulative_filled.units > 0U
                       ? wire::ExecutionStatus::PartiallyFilled
                       : wire::ExecutionStatus::Working;
        case ParentState::Filled:
            return wire::ExecutionStatus::Filled;
        case ParentState::Canceled:
            return wire::ExecutionStatus::Canceled;
        case ParentState::Rejected:
            return wire::ExecutionStatus::Rejected;
        case ParentState::Suspended:
            return wire::ExecutionStatus::Ambiguous;
    }
    return wire::ExecutionStatus::Working;
}

struct TrackedParentEntry final {
    std::uint64_t parent_id{};
    std::uint64_t originating_request_id{1U};
    wire::Side side{wire::Side::Buy};
    std::uint64_t requested_quantity{};
    std::int64_t limit_price{};
    std::uint64_t last_cumulative_filled{};
    std::uint64_t generation{};
};

// Fixed-capacity table pre-allocated at server startup so hot-path order
// submission and report translation perform zero heap allocations.
class FixedParentTracker final {
public:
    explicit FixedParentTracker(const std::size_t capacity)
        : entries_(std::max<std::size_t>(256U, capacity * 2U)) {}

    void record_new(
        const std::uint64_t parent_id,
        const std::uint64_t request_id,
        const wire::Side side,
        const std::uint64_t quantity,
        const std::int64_t price) noexcept {
        std::lock_guard lock(mutex_);
        TrackedParentEntry* empty_or_oldest = nullptr;
        for (auto& entry : entries_) {
            if (entry.parent_id == parent_id) {
                entry.originating_request_id = request_id;
                entry.side = side;
                entry.requested_quantity = quantity;
                entry.limit_price = price;
                entry.last_cumulative_filled = 0U;
                entry.generation = ++generation_;
                return;
            }
            if (entry.parent_id == 0U) {
                if (empty_or_oldest == nullptr ||
                    empty_or_oldest->parent_id != 0U) {
                    empty_or_oldest = &entry;
                }
            } else if (
                empty_or_oldest == nullptr ||
                (empty_or_oldest->parent_id != 0U &&
                 entry.generation < empty_or_oldest->generation)) {
                empty_or_oldest = &entry;
            }
        }
        if (empty_or_oldest != nullptr) {
            *empty_or_oldest = TrackedParentEntry{
                parent_id,
                request_id,
                side,
                quantity,
                price,
                0U,
                ++generation_,
            };
        }
    }

    void record_replace(
        const std::uint64_t parent_id,
        const std::uint64_t request_id,
        const std::uint64_t new_total_quantity,
        const std::int64_t new_limit_price) noexcept {
        std::lock_guard lock(mutex_);
        for (auto& entry : entries_) {
            if (entry.parent_id == parent_id) {
                entry.originating_request_id = request_id;
                entry.requested_quantity = new_total_quantity;
                entry.limit_price = new_limit_price;
                entry.generation = ++generation_;
                return;
            }
        }
    }

    [[nodiscard]] TrackedParentEntry consume_progress(
        const ParentReport& report) noexcept {
        std::lock_guard lock(mutex_);
        for (auto& entry : entries_) {
            if (entry.parent_id == report.parent.value()) {
                TrackedParentEntry snapshot = entry;
                if (report.cumulative_filled.units >
                    entry.last_cumulative_filled) {
                    entry.last_cumulative_filled =
                        report.cumulative_filled.units;
                }
                return snapshot;
            }
        }
        return TrackedParentEntry{
            report.parent.value(),
            1U,
            wire::Side::Buy,
            report.cumulative_filled.units + report.explicit_remainder.units,
            0,
            0U,
            0U,
        };
    }

private:
    std::mutex mutex_;
    std::vector<TrackedParentEntry> entries_;
    std::uint64_t generation_{};
};

}  // namespace

struct SobpIngressServer::Impl final {
    WinsockGuard winsock;
    SorRuntime& runtime;
    SobpIngressConfig config;
    std::function<wire::ApplianceStatus()> status_provider;
    FixedParentTracker tracker;
    runtime::BoundedQueue<wire::ExecutionPayload> outbound_executions;

    mutable std::mutex socket_mutex;
    NativeSocket listen_socket{kInvalidSocket};
    NativeSocket active_client{kInvalidSocket};
    std::atomic<bool> running_flag{false};
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> accepting_new{true};
    std::atomic<bool> status_dirty{false};
    std::atomic<std::uint16_t> actual_port{0U};
    std::atomic<std::uint64_t> report_sequence{1U};
    std::string actual_host;

    mutable std::mutex tuning_mutex;
    HostTuningOutcome io_affinity;
    HostTuningOutcome busy_poll;
    std::thread worker;

    Impl(
        SorRuntime& rt,
        SobpIngressConfig cfg,
        std::function<wire::ApplianceStatus()> provider)
        : runtime(rt),
          config(std::move(cfg)),
          status_provider(std::move(provider)),
          tracker(config.max_active_parents),
          outbound_executions(std::max<std::size_t>(
              64U,
              config.report_queue_capacity)) {
        if (config.default_venue_id == 0U) {
            config.default_venue_id = 1U;
        }
    }

    ~Impl() { stop(); }

    void start() {
        bool expected = false;
        if (!running_flag.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            return;
        }
        stop_flag.store(false, std::memory_order_release);
        const auto parsed = parse_endpoint(config.listen_endpoint);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(parsed.port);
        if (::inet_pton(AF_INET, parsed.host.c_str(), &addr.sin_addr) != 1) {
            running_flag.store(false, std::memory_order_release);
            throw SobpTransportError(
                "invalid SOBP ingress bind host: " + parsed.host);
        }
        const NativeSocket sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == kInvalidSocket) {
            running_flag.store(false, std::memory_order_release);
            throw SobpTransportError("failed creating SOBP ingress socket");
        }
#ifndef _WIN32
        int reuse = 1;
        (void)::setsockopt(
            sock,
            SOL_SOCKET,
            SO_REUSEADDR,
            reinterpret_cast<const char*>(&reuse),
            sizeof(reuse));
#endif
        {
            const auto bp = apply_socket_busy_poll(
                static_cast<std::intptr_t>(sock), config.socket_busy_poll_us);
            std::lock_guard lock(tuning_mutex);
            busy_poll = bp;
        }
        if (::bind(
                sock,
                reinterpret_cast<const sockaddr*>(&addr),
                static_cast<int>(sizeof(addr))) != 0) {
            const int err = last_socket_error();
            close_socket(sock);
            running_flag.store(false, std::memory_order_release);
            throw SobpTransportError(
                "failed binding SOBP ingress endpoint " +
                config.listen_endpoint + " (error " + std::to_string(err) +
                ")");
        }
        sockaddr_in bound{};
#ifdef _WIN32
        int bound_len = static_cast<int>(sizeof(bound));
#else
        socklen_t bound_len = static_cast<socklen_t>(sizeof(bound));
#endif
        if (::getsockname(
                sock, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
            close_socket(sock);
            running_flag.store(false, std::memory_order_release);
            throw SobpTransportError("getsockname failed on SOBP ingress");
        }
        if (::listen(sock, 8) != 0) {
            close_socket(sock);
            running_flag.store(false, std::memory_order_release);
            throw SobpTransportError("listen failed on SOBP ingress");
        }
        actual_host = parsed.host == "0.0.0.0" ? "127.0.0.1" : parsed.host;
        actual_port.store(ntohs(bound.sin_port), std::memory_order_release);
        {
            std::lock_guard lock(socket_mutex);
            listen_socket = sock;
        }
        worker = std::thread([this] { run_loop(); });
    }

    void stop() noexcept {
        stop_flag.store(true, std::memory_order_release);
        NativeSocket listener = kInvalidSocket;
        NativeSocket client = kInvalidSocket;
        {
            std::lock_guard lock(socket_mutex);
            listener = std::exchange(listen_socket, kInvalidSocket);
            client = std::exchange(active_client, kInvalidSocket);
        }
        if (client != kInvalidSocket) {
            shutdown_socket(client);
            close_socket(client);
        }
        if (listener != kInvalidSocket) {
            shutdown_socket(listener);
            close_socket(listener);
        }
        if (worker.joinable()) {
            worker.join();
        }
        running_flag.store(false, std::memory_order_release);
    }

    [[nodiscard]] wire::ApplianceStatus current_status() const noexcept {
        if (status_provider) {
            try {
                return status_provider();
            } catch (...) {
            }
        }
        if (runtime.failed()) {
            return wire::ApplianceStatus::Failed;
        }
        if (!accepting_new.load(std::memory_order_acquire)) {
            return wire::ApplianceStatus::Maintenance;
        }
        if (runtime.recovery_pending()) {
            return wire::ApplianceStatus::RecoveryOnly;
        }
        return wire::ApplianceStatus::Ready;
    }

    void on_parent_report(const ParentReport& report) noexcept {
        if (!report.parent) {
            return;
        }
        const TrackedParentEntry tracked = tracker.consume_progress(report);
        wire::ExecutionPayload exec;
        exec.originating_request_id =
            tracked.originating_request_id != 0U
                ? tracked.originating_request_id
                : 1U;
        exec.parent_order_id = report.parent.value();
        exec.child_order_id = 1U;
        exec.venue_id = config.default_venue_id;
        exec.status = map_parent_report_status(report);
        exec.side = tracked.side;
        exec.cumulative_quantity = report.cumulative_filled.units;
        exec.last_quantity =
            report.cumulative_filled.units > tracked.last_cumulative_filled
                ? (report.cumulative_filled.units -
                   tracked.last_cumulative_filled)
                : 0U;
        exec.last_price = exec.last_quantity > 0U ? tracked.limit_price : 0;
        const bool terminal =
            report.state == ParentState::Filled ||
            report.state == ParentState::Canceled ||
            report.state == ParentState::Rejected;
        if (terminal) {
            exec.leaves_quantity = 0U;
        } else {
            const std::uint64_t consumed =
                report.cumulative_filled.units +
                report.explicit_remainder.units;
            exec.leaves_quantity =
                tracked.requested_quantity > consumed
                    ? (tracked.requested_quantity - consumed)
                    : 0U;
        }
        std::array<char, 24U> id_buf{};
        id_buf[0] = 'P';
        id_buf[1] = 'R';
        id_buf[2] = '-';
        const std::uint64_t seq =
            report_sequence.fetch_add(1U, std::memory_order_relaxed);
        const auto digits =
            std::to_chars(id_buf.data() + 3U, id_buf.data() + id_buf.size(), seq);
        const std::size_t len =
            digits.ec == std::errc{}
                ? static_cast<std::size_t>(digits.ptr - id_buf.data())
                : 3U;
        assign_truncated_text(
            exec.execution_id, std::string_view{id_buf.data(), len});
        (void)outbound_executions.try_push(exec);
    }

    [[nodiscard]] bool send_validated(
        const NativeSocket client,
        wire::SessionValidator& validator,
        std::array<std::byte, wire::maximum_frame_size>& tx_buf,
        wire::Message& msg) noexcept {
        msg.header.message_type = wire::message_type_of(msg.payload);
        msg.header.sequence = validator.next_outbound_sequence();
        msg.header.send_time_ns = monotonic_now_ns();
        const auto valid = validator.validate_outbound(msg);
        if (!valid.accepted()) {
            return false;
        }
        const auto encoded = wire::encode_to(msg, tx_buf);
        if (!encoded) {
            return false;
        }
        return send_all(
            client,
            std::span<const std::byte>{tx_buf}.first(encoded.bytes_written));
    }

    [[nodiscard]] bool send_status_frame(
        const NativeSocket client,
        wire::SessionValidator& validator,
        std::array<std::byte, wire::maximum_frame_size>& tx_buf,
        const std::uint64_t session_id,
        std::uint64_t& next_status_req_id) noexcept {
        wire::StatusPayload status;
        status.status = current_status();
        status.routing_enabled =
            status.status == wire::ApplianceStatus::Ready &&
            accepting_new.load(std::memory_order_acquire);
        status.kill_switch_active = false;
        try {
            const SorSnapshot snap = runtime.inspect();
            status.routing_enabled =
                snap.routing_enabled &&
                accepting_new.load(std::memory_order_acquire);
            status.kill_switch_active = snap.kill_switch;
            status.last_ingress_sequence = snap.last_ingress_sequence;
            status.active_parents =
                static_cast<std::uint32_t>(snap.parents.size());
            status.active_children =
                static_cast<std::uint32_t>(snap.children.size());
        } catch (...) {
        }
        status.normal_credits_available = validator.peer_credits().normal;
        status.cancel_credits_available = validator.peer_credits().cancel;
        assign_truncated_text(status.detail, "sorxd status");

        wire::Message frame;
        frame.header.message_type = wire::MessageType::Status;
        frame.header.flags = wire::flag(wire::HeaderFlag::Administrative);
        frame.header.session_id = session_id;
        frame.header.request_id = next_status_req_id++;
        frame.payload = status;
        return send_validated(client, validator, tx_buf, frame);
    }

    void serve_session(const NativeSocket client) noexcept {
        configure_tcp_socket(client, std::chrono::milliseconds{1'000});
        (void)apply_socket_busy_poll(
            static_cast<std::intptr_t>(client), config.socket_busy_poll_us);

        // Drain any stale report left over from an unconnected window before
        // establishing a fresh client session.
        while (outbound_executions.try_pop().has_value()) {
        }

        std::array<std::byte, wire::maximum_frame_size> rx_buf{};
        std::array<std::byte, wire::maximum_frame_size> tx_buf{};
        std::optional<wire::SessionValidator> validator;
        std::uint64_t session_id = 0U;
        std::uint64_t next_status_req_id = 1'000'000'000ULL;

        while (!stop_flag.load(std::memory_order_acquire)) {
            if (validator.has_value() &&
                validator->state() == wire::SessionState::Established) {
                while (auto exec = outbound_executions.try_pop()) {
                    wire::Message out_msg;
                    out_msg.header.message_type = wire::MessageType::Execution;
                    out_msg.header.session_id = session_id;
                    out_msg.header.request_id = exec->originating_request_id;
                    out_msg.payload = *exec;
                    if (!send_validated(client, *validator, tx_buf, out_msg)) {
                        return;
                    }
                }
                if (status_dirty.exchange(false, std::memory_order_acq_rel)) {
                    if (!send_status_frame(
                            client,
                            *validator,
                            tx_buf,
                            session_id,
                            next_status_req_id)) {
                        return;
                    }
                }
                if (validator->heartbeat_expired(monotonic_now_ns())) {
                    return;
                }
            }

            if (!wait_readable(client, std::chrono::milliseconds{2})) {
                continue;
            }
            wire::DecodeResult decoded;
            if (!read_sobp_frame(client, rx_buf, decoded) || !decoded) {
                return;
            }
            const wire::Message& msg = *decoded.message;
            const std::uint64_t now_ns = monotonic_now_ns();

            if (!validator.has_value()) {
                if (msg.header.message_type != wire::MessageType::Logon ||
                    msg.header.session_id == 0U) {
                    return;
                }
                const auto& logon = std::get<wire::LogonPayload>(msg.payload);
                if (!config.expected_account_id.empty() &&
                    wire::text_view(logon.account_context) !=
                        config.expected_account_id) {
                    return;
                }
                session_id = msg.header.session_id;
                wire::SessionPolicy policy;
                policy.local_role = wire::EndpointRole::Server;
                policy.session_id = session_id;
                policy.maximum_normal_credits =
                    std::max<std::uint16_t>(64U, config.initial_normal_credits);
                policy.maximum_cancel_credits =
                    std::max<std::uint16_t>(64U, config.initial_cancel_credits);
                policy.minimum_heartbeat_interval_ms = 50U;
                policy.maximum_heartbeat_interval_ms = 60'000U;
                policy.request_history_capacity = 256U;
                validator.emplace(policy);
            }

            const auto check = validator->validate_inbound(msg, now_ns);
            if (!check.accepted()) {
                if (check.error == wire::SessionError::NormalCreditsExhausted ||
                    check.error == wire::SessionError::CancelCreditsExhausted) {
                    wire::RejectPayload rej;
                    rej.rejected_request_id = msg.header.request_id;
                    rej.code = wire::RejectCode::CreditsExhausted;
                    rej.rejected_type = msg.header.message_type;
                    assign_truncated_text(rej.detail, "session credits exhausted");
                    wire::Message out;
                    out.header.message_type = wire::MessageType::Reject;
                    out.header.flags = wire::flag(wire::HeaderFlag::Response);
                    out.header.session_id = session_id;
                    out.header.request_id = msg.header.request_id;
                    out.payload = rej;
                    if (!send_validated(client, *validator, tx_buf, out)) {
                        return;
                    }
                    continue;
                }
                return;
            }

            switch (msg.header.message_type) {
                case wire::MessageType::Logon: {
                    const auto& in_logon =
                        std::get<wire::LogonPayload>(msg.payload);
                    wire::LogonPayload resp_logon = in_logon;
                    resp_logon.minimum_version = wire::version;
                    resp_logon.maximum_version = wire::version;

                    wire::Message resp;
                    resp.header.message_type = wire::MessageType::Logon;
                    resp.header.flags = wire::flag(wire::HeaderFlag::Response);
                    resp.header.session_id = session_id;
                    resp.header.normal_credit_grant =
                        config.initial_normal_credits;
                    resp.header.cancel_credit_grant =
                        config.initial_cancel_credits;
                    resp.payload = resp_logon;
                    if (!send_validated(client, *validator, tx_buf, resp)) {
                        return;
                    }
                    status_dirty.store(false, std::memory_order_release);
                    if (!send_status_frame(
                            client,
                            *validator,
                            tx_buf,
                            session_id,
                            next_status_req_id)) {
                        return;
                    }
                    break;
                }
                case wire::MessageType::Heartbeat: {
                    if (!send_status_frame(
                            client,
                            *validator,
                            tx_buf,
                            session_id,
                            next_status_req_id)) {
                        return;
                    }
                    break;
                }
                case wire::MessageType::NewOrder: {
                    const auto& body =
                        std::get<wire::NewOrderPayload>(msg.payload);
                    if (!accepting_new.load(std::memory_order_acquire)) {
                        wire::RejectPayload rej;
                        rej.rejected_request_id = msg.header.request_id;
                        rej.code = wire::RejectCode::RoutingUnavailable;
                        rej.rejected_type = wire::MessageType::NewOrder;
                        assign_truncated_text(
                            rej.detail, "daemon shutting down");
                        wire::Message out;
                        out.header.message_type = wire::MessageType::Reject;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.normal_credit_grant = 1U;
                        out.payload = rej;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                        break;
                    }
                    tracker.record_new(
                        body.parent_order_id,
                        msg.header.request_id,
                        body.side,
                        body.quantity,
                        body.limit_price);
                    const ParentOrder order{
                        ParentOrderId{body.parent_order_id},
                        InstrumentId{body.instrument_id},
                        to_core_side(body.side),
                        Quantity{body.quantity},
                        Price{body.limit_price},
                        to_core_intent(body.intent),
                    };
                    const CommandReceipt receipt = runtime.submit(order);
                    if (receipt.accepted()) {
                        wire::DurableAckPayload ack;
                        ack.acknowledged_request_id = msg.header.request_id;
                        ack.journal_record_id =
                            receipt.journal_record_id != 0U
                                ? receipt.journal_record_id
                                : 1U;
                        ack.ingress_sequence =
                            receipt.ingress_sequence != 0U
                                ? receipt.ingress_sequence
                                : 1U;
                        ack.acknowledged_type = wire::MessageType::NewOrder;

                        wire::Message out;
                        out.header.message_type = wire::MessageType::DurableAck;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.normal_credit_grant = 1U;
                        out.payload = ack;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                    } else {
                        wire::RejectPayload rej;
                        rej.rejected_request_id = msg.header.request_id;
                        rej.code = map_command_error(receipt.error);
                        rej.rejected_type = wire::MessageType::NewOrder;
                        assign_truncated_text(
                            rej.detail, command_error_text(receipt.error));

                        wire::Message out;
                        out.header.message_type = wire::MessageType::Reject;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.normal_credit_grant = 1U;
                        out.payload = rej;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                    }
                    break;
                }
                case wire::MessageType::CancelOrder: {
                    const auto& body =
                        std::get<wire::CancelOrderPayload>(msg.payload);
                    const CommandReceipt receipt =
                        runtime.cancel(ParentOrderId{body.parent_order_id});
                    if (receipt.accepted()) {
                        wire::DurableAckPayload ack;
                        ack.acknowledged_request_id = msg.header.request_id;
                        ack.journal_record_id =
                            receipt.journal_record_id != 0U
                                ? receipt.journal_record_id
                                : 1U;
                        ack.ingress_sequence =
                            receipt.ingress_sequence != 0U
                                ? receipt.ingress_sequence
                                : 1U;
                        ack.acknowledged_type = wire::MessageType::CancelOrder;

                        wire::Message out;
                        out.header.message_type = wire::MessageType::DurableAck;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.cancel_credit_grant = 1U;
                        out.payload = ack;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                    } else {
                        wire::RejectPayload rej;
                        rej.rejected_request_id = msg.header.request_id;
                        rej.code = map_command_error(receipt.error);
                        rej.rejected_type = wire::MessageType::CancelOrder;
                        assign_truncated_text(
                            rej.detail, command_error_text(receipt.error));

                        wire::Message out;
                        out.header.message_type = wire::MessageType::Reject;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.cancel_credit_grant = 1U;
                        out.payload = rej;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                    }
                    break;
                }
                case wire::MessageType::ReplaceOrder: {
                    const auto& body =
                        std::get<wire::ReplaceOrderPayload>(msg.payload);
                    if (!accepting_new.load(std::memory_order_acquire)) {
                        wire::RejectPayload rej;
                        rej.rejected_request_id = msg.header.request_id;
                        rej.code = wire::RejectCode::RoutingUnavailable;
                        rej.rejected_type = wire::MessageType::ReplaceOrder;
                        assign_truncated_text(
                            rej.detail, "daemon shutting down");
                        wire::Message out;
                        out.header.message_type = wire::MessageType::Reject;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.normal_credit_grant = 1U;
                        out.payload = rej;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                        break;
                    }
                    tracker.record_replace(
                        body.parent_order_id,
                        msg.header.request_id,
                        body.new_total_quantity,
                        body.new_limit_price);
                    const ParentReplace repl{
                        ParentOrderId{body.parent_order_id},
                        Quantity{body.new_total_quantity},
                        Price{body.new_limit_price},
                    };
                    const CommandReceipt receipt = runtime.replace(repl);
                    if (receipt.accepted()) {
                        wire::DurableAckPayload ack;
                        ack.acknowledged_request_id = msg.header.request_id;
                        ack.journal_record_id =
                            receipt.journal_record_id != 0U
                                ? receipt.journal_record_id
                                : 1U;
                        ack.ingress_sequence =
                            receipt.ingress_sequence != 0U
                                ? receipt.ingress_sequence
                                : 1U;
                        ack.acknowledged_type = wire::MessageType::ReplaceOrder;

                        wire::Message out;
                        out.header.message_type = wire::MessageType::DurableAck;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.normal_credit_grant = 1U;
                        out.payload = ack;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                    } else {
                        wire::RejectPayload rej;
                        rej.rejected_request_id = msg.header.request_id;
                        rej.code = map_command_error(receipt.error);
                        rej.rejected_type = wire::MessageType::ReplaceOrder;
                        assign_truncated_text(
                            rej.detail, command_error_text(receipt.error));

                        wire::Message out;
                        out.header.message_type = wire::MessageType::Reject;
                        out.header.flags =
                            wire::flag(wire::HeaderFlag::Response);
                        out.header.session_id = session_id;
                        out.header.request_id = msg.header.request_id;
                        out.header.normal_credit_grant = 1U;
                        out.payload = rej;
                        if (!send_validated(client, *validator, tx_buf, out)) {
                            return;
                        }
                    }
                    break;
                }
                case wire::MessageType::MassCancel: {
                    const auto& body =
                        std::get<wire::MassCancelPayload>(msg.payload);
                    const SorSnapshot snap = runtime.inspect();
                    std::uint64_t last_record_id = 1U;
                    std::uint64_t last_ingress =
                        snap.last_ingress_sequence != 0U
                            ? snap.last_ingress_sequence
                            : 1U;
                    for (const auto& p : snap.parents) {
                        if (p.state == ParentState::Filled ||
                            p.state == ParentState::Canceled ||
                            p.state == ParentState::Rejected) {
                            continue;
                        }
                        if (body.side_filter == 1U &&
                            p.order.side != Side::Buy) {
                            continue;
                        }
                        if (body.side_filter == 2U &&
                            p.order.side != Side::Sell) {
                            continue;
                        }
                        if ((body.scope == wire::MassCancelScope::Instrument ||
                             body.scope ==
                                 wire::MassCancelScope::InstrumentAndVenue) &&
                            p.order.instrument.value() != body.instrument_id) {
                            continue;
                        }
                        if (body.scope == wire::MassCancelScope::Venue ||
                            body.scope ==
                                wire::MassCancelScope::InstrumentAndVenue) {
                            bool matches_venue = false;
                            for (const auto& c : snap.children) {
                                if (c.parent == p.order.id &&
                                    c.venue.value() == body.venue_id) {
                                    matches_venue = true;
                                    break;
                                }
                            }
                            if (!matches_venue) {
                                continue;
                            }
                        }
                        const auto rc = runtime.cancel(p.order.id);
                        if (rc.accepted()) {
                            if (rc.journal_record_id != 0U) {
                                last_record_id = rc.journal_record_id;
                            }
                            if (rc.ingress_sequence != 0U) {
                                last_ingress = rc.ingress_sequence;
                            }
                        }
                    }
                    wire::DurableAckPayload ack;
                    ack.acknowledged_request_id = msg.header.request_id;
                    ack.journal_record_id = last_record_id;
                    ack.ingress_sequence = last_ingress;
                    ack.acknowledged_type = wire::MessageType::MassCancel;

                    wire::Message out;
                    out.header.message_type = wire::MessageType::DurableAck;
                    out.header.flags = wire::flag(wire::HeaderFlag::Response);
                    out.header.session_id = session_id;
                    out.header.request_id = msg.header.request_id;
                    out.header.cancel_credit_grant = 1U;
                    out.payload = ack;
                    if (!send_validated(client, *validator, tx_buf, out)) {
                        return;
                    }
                    break;
                }
                default:
                    return;
            }
        }
    }

    void run_loop() noexcept {
        {
            const auto outcome =
                apply_current_thread_cpu_affinity(config.io_cpu);
            std::lock_guard lock(tuning_mutex);
            io_affinity = outcome;
        }
        while (!stop_flag.load(std::memory_order_acquire)) {
            NativeSocket listener = kInvalidSocket;
            {
                std::lock_guard lock(socket_mutex);
                listener = listen_socket;
            }
            if (listener == kInvalidSocket) {
                break;
            }
            const NativeSocket client = ::accept(listener, nullptr, nullptr);
            if (client == kInvalidSocket) {
                if (stop_flag.load(std::memory_order_acquire)) {
                    break;
                }
                continue;
            }
            {
                std::lock_guard lock(socket_mutex);
                if (stop_flag.load(std::memory_order_acquire)) {
                    close_socket(client);
                    break;
                }
                active_client = client;
            }
            serve_session(client);
            {
                std::lock_guard lock(socket_mutex);
                if (active_client == client) {
                    active_client = kInvalidSocket;
                }
            }
            shutdown_socket(client);
            close_socket(client);
        }
    }
};

SobpIngressServer::SobpIngressServer(
    SorRuntime& runtime,
    SobpIngressConfig config,
    std::function<protocol::sobp_v1::ApplianceStatus()> status_provider)
    : impl_(std::make_unique<Impl>(
          runtime,
          std::move(config),
          std::move(status_provider))) {}

SobpIngressServer::~SobpIngressServer() = default;

void SobpIngressServer::start() { impl_->start(); }
void SobpIngressServer::stop() noexcept { impl_->stop(); }
void SobpIngressServer::set_accepting_new_orders(
    const bool accepting) noexcept {
    impl_->accepting_new.store(accepting, std::memory_order_release);
    impl_->status_dirty.store(true, std::memory_order_release);
}
void SobpIngressServer::notify_status_changed() noexcept {
    impl_->status_dirty.store(true, std::memory_order_release);
}
bool SobpIngressServer::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}
std::uint16_t SobpIngressServer::bound_port() const noexcept {
    return impl_->actual_port.load(std::memory_order_acquire);
}
std::string SobpIngressServer::bound_endpoint() const {
    const auto port = bound_port();
    if (port == 0U || impl_->actual_host.empty()) {
        return impl_->config.listen_endpoint;
    }
    return impl_->actual_host + ":" + std::to_string(port);
}
HostTuningOutcome SobpIngressServer::io_affinity_outcome() const {
    std::lock_guard lock(impl_->tuning_mutex);
    return impl_->io_affinity;
}
HostTuningOutcome SobpIngressServer::busy_poll_outcome() const {
    std::lock_guard lock(impl_->tuning_mutex);
    return impl_->busy_poll;
}
void SobpIngressServer::on_parent_report(const ParentReport& report) {
    impl_->on_parent_report(report);
}

// ---------------------------------------------------------------------------
// SobpClient
// ---------------------------------------------------------------------------

struct SobpClient::Impl final {
    WinsockGuard winsock;
    std::string endpoint;
    std::uint64_t session_id;
    std::chrono::milliseconds timeout;
    NativeSocket sock{kInvalidSocket};
    std::optional<wire::SessionValidator> validator;
    std::array<std::byte, wire::maximum_frame_size> rx_buf{};
    std::array<std::byte, wire::maximum_frame_size> tx_buf{};
    std::vector<wire::Message> buffered_async;
    wire::ApplianceStatus observed_status{wire::ApplianceStatus::Bootstrapping};

    Impl(
        std::string ep,
        const std::uint64_t sid,
        const std::chrono::milliseconds to)
        : endpoint(std::move(ep)), session_id(sid), timeout(to) {
        if (session_id == 0U) {
            throw SobpTransportError("SOBP session_id must be nonzero");
        }
    }

    ~Impl() { close(); }

    void close() noexcept {
        if (sock != kInvalidSocket) {
            shutdown_socket(sock);
            close_socket(sock);
            sock = kInvalidSocket;
        }
        validator.reset();
        buffered_async.clear();
    }

    void send_frame(wire::Message& msg) {
        if (sock == kInvalidSocket || !validator.has_value()) {
            throw SobpTransportError("SOBP client is not connected");
        }
        msg.header.message_type = wire::message_type_of(msg.payload);
        msg.header.session_id = session_id;
        msg.header.sequence = validator->next_outbound_sequence();
        msg.header.send_time_ns = monotonic_now_ns();
        const auto valid = validator->validate_outbound(msg);
        if (!valid.accepted()) {
            throw SobpTransportError("SOBP client outbound validation failed");
        }
        const auto encoded = wire::encode_to(msg, tx_buf);
        if (!encoded) {
            throw SobpTransportError("SOBP client frame encode failed");
        }
        if (!send_all(
                sock,
                std::span<const std::byte>{tx_buf}.first(
                    encoded.bytes_written))) {
            throw SobpTransportError("SOBP client socket send failed");
        }
    }

    [[nodiscard]] wire::Message read_next_blocking() {
        wire::DecodeResult decoded;
        if (!read_sobp_frame(sock, rx_buf, decoded) || !decoded) {
            throw SobpTransportError("SOBP client failed reading response");
        }
        const auto check =
            validator->validate_inbound(*decoded.message, monotonic_now_ns());
        if (!check.accepted()) {
            throw SobpTransportError("SOBP client inbound validation failed");
        }
        if (decoded.message->header.message_type == wire::MessageType::Status) {
            observed_status =
                std::get<wire::StatusPayload>(decoded.message->payload).status;
        }
        return std::move(*decoded.message);
    }

    [[nodiscard]] wire::Message send_command_wait_ack_or_reject(
        wire::Message& cmd,
        const std::uint64_t request_id) {
        send_frame(cmd);
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            wire::Message incoming = read_next_blocking();
            if ((incoming.header.message_type ==
                     wire::MessageType::DurableAck ||
                 incoming.header.message_type == wire::MessageType::Reject) &&
                incoming.header.request_id == request_id) {
                return incoming;
            }
            buffered_async.push_back(std::move(incoming));
        }
        throw SobpTransportError(
            "timed out waiting for SOBP DurableAck/Reject");
    }
};

SobpClient::SobpClient(
    std::string endpoint,
    const std::uint64_t session_id,
    const std::chrono::milliseconds timeout)
    : impl_(std::make_unique<Impl>(std::move(endpoint), session_id, timeout)) {}

SobpClient::~SobpClient() = default;

void SobpClient::close() noexcept { impl_->close(); }

void SobpClient::connect_and_logon(
    const std::string_view account_context,
    const std::uint64_t client_instance_id,
    const std::uint32_t heartbeat_interval_ms) {
    impl_->close();
    const auto parsed = parse_endpoint(impl_->endpoint);
    if (parsed.port == 0U) {
        throw SobpTransportError("SOBP client port must be nonzero");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(parsed.port);
    if (::inet_pton(AF_INET, parsed.host.c_str(), &addr.sin_addr) != 1) {
        throw SobpTransportError("invalid IPv4 SOBP host: " + parsed.host);
    }
    const NativeSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) {
        throw SobpTransportError("failed creating SOBP client socket");
    }
    configure_tcp_socket(s, impl_->timeout);
    if (::connect(
            s,
            reinterpret_cast<const sockaddr*>(&addr),
            static_cast<int>(sizeof(addr))) != 0) {
        const int err = last_socket_error();
        close_socket(s);
        throw SobpTransportError(
            "failed connecting to SOBP ingress " + impl_->endpoint +
            " (error " + std::to_string(err) + ")");
    }
    impl_->sock = s;

    wire::SessionPolicy policy;
    policy.local_role = wire::EndpointRole::Client;
    policy.session_id = impl_->session_id;
    policy.maximum_normal_credits = 1'024U;
    policy.maximum_cancel_credits = 1'024U;
    policy.minimum_heartbeat_interval_ms = 50U;
    policy.maximum_heartbeat_interval_ms = 60'000U;
    policy.request_history_capacity = 256U;
    impl_->validator.emplace(policy);

    wire::LogonPayload logon;
    logon.minimum_version = wire::version;
    logon.maximum_version = wire::version;
    logon.heartbeat_interval_ms = heartbeat_interval_ms;
    logon.client_instance_id = client_instance_id;
    logon.resume_from_sequence = 0U;
    if (!wire::assign_text(logon.account_context, account_context)) {
        impl_->close();
        throw SobpTransportError("invalid SOBP account_context");
    }
    wire::Message msg;
    msg.header.message_type = wire::MessageType::Logon;
    msg.payload = logon;
    impl_->send_frame(msg);

    const wire::Message resp = impl_->read_next_blocking();
    if (resp.header.message_type != wire::MessageType::Logon) {
        impl_->close();
        throw SobpTransportError("expected SOBP Logon response");
    }
    // Consume the initial Status frame emitted right after Logon response.
    const wire::Message initial_status = impl_->read_next_blocking();
    if (initial_status.header.message_type != wire::MessageType::Status) {
        impl_->buffered_async.push_back(initial_status);
    }
}

wire::Message SobpClient::send_new_order(
    const std::uint64_t request_id,
    const wire::NewOrderPayload& payload) {
    wire::Message msg;
    msg.header.message_type = wire::MessageType::NewOrder;
    msg.header.request_id = request_id;
    msg.header.normal_credit_consumed = 1U;
    msg.payload = payload;
    return impl_->send_command_wait_ack_or_reject(msg, request_id);
}

wire::Message SobpClient::send_cancel_order(
    const std::uint64_t request_id,
    const wire::CancelOrderPayload& payload) {
    wire::Message msg;
    msg.header.message_type = wire::MessageType::CancelOrder;
    msg.header.request_id = request_id;
    msg.header.cancel_credit_consumed = 1U;
    msg.payload = payload;
    return impl_->send_command_wait_ack_or_reject(msg, request_id);
}

wire::Message SobpClient::send_replace_order(
    const std::uint64_t request_id,
    const wire::ReplaceOrderPayload& payload) {
    wire::Message msg;
    msg.header.message_type = wire::MessageType::ReplaceOrder;
    msg.header.request_id = request_id;
    msg.header.normal_credit_consumed = 1U;
    msg.payload = payload;
    return impl_->send_command_wait_ack_or_reject(msg, request_id);
}

wire::Message SobpClient::send_mass_cancel(
    const std::uint64_t request_id,
    const wire::MassCancelPayload& payload) {
    wire::Message msg;
    msg.header.message_type = wire::MessageType::MassCancel;
    msg.header.request_id = request_id;
    msg.header.cancel_credit_consumed = 1U;
    msg.payload = payload;
    return impl_->send_command_wait_ack_or_reject(msg, request_id);
}

void SobpClient::send_heartbeat() {
    wire::HeartbeatPayload hb;
    hb.last_received_sequence =
        impl_->validator && impl_->validator->next_inbound_sequence() > 1U
            ? impl_->validator->next_inbound_sequence() - 1U
            : 0U;
    hb.monotonic_time_ns = monotonic_now_ns();
    wire::Message msg;
    msg.header.message_type = wire::MessageType::Heartbeat;
    msg.payload = hb;
    impl_->send_frame(msg);
}

std::optional<wire::Message> SobpClient::poll_message(
    const std::chrono::milliseconds wait_timeout) {
    if (!impl_->buffered_async.empty()) {
        wire::Message head = std::move(impl_->buffered_async.front());
        impl_->buffered_async.erase(impl_->buffered_async.begin());
        return head;
    }
    if (!wait_readable(impl_->sock, wait_timeout)) {
        return std::nullopt;
    }
    return impl_->read_next_blocking();
}

wire::ApplianceStatus SobpClient::last_status() const noexcept {
    return impl_->observed_status;
}

}  // namespace sorx::appliance
