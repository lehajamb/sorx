#include "sorx/appliance/management_ipc.hpp"

#include "sorx/persistence/journal.hpp"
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

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace sorx::appliance {
namespace {

using persistence::ByteBuffer;
using persistence::CanonicalReader;
using persistence::CanonicalWriter;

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
            throw ManagementIpcError(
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

struct ParsedEndpoint final {
    std::string host;
    std::uint16_t port{};
};

[[nodiscard]] ParsedEndpoint parse_endpoint(const std::string_view text) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos || colon == 0U ||
        colon + 1U >= text.size()) {
        throw ManagementIpcError(
            "invalid management endpoint: " + std::string{text});
    }
    const auto port_text = text.substr(colon + 1U);
    std::uint32_t port = 0U;
    const auto parsed = std::from_chars(
        port_text.data(), port_text.data() + port_text.size(), port);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != port_text.data() + port_text.size() || port > 65'535U) {
        throw ManagementIpcError(
            "invalid management port: " + std::string{text});
    }
    std::string host{text.substr(0U, colon)};
    if (host == "localhost") {
        host = "127.0.0.1";
    }
    return ParsedEndpoint{
        std::move(host),
        static_cast<std::uint16_t>(port),
    };
}

void set_socket_timeout(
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

[[nodiscard]] bool send_all(
    const NativeSocket s,
    const std::span<const std::byte> bytes) noexcept {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto chunk = std::min<std::size_t>(bytes.size() - offset, 65'536U);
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
            std::min<std::size_t>(destination.size() - offset, 65'536U);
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

struct ManagementFrame final {
    ManagementOp op{ManagementOp::GetStatus};
    ManagementStatus status{ManagementStatus::Ok};
    ByteBuffer payload;
};

[[nodiscard]] ByteBuffer encode_frame(
    const ManagementOp op,
    const ManagementStatus status,
    const std::span<const std::byte> payload) {
    if (payload.size() > kMaximumManagementPayloadBytes) {
        throw ManagementIpcError("management frame payload exceeds 1 MiB cap");
    }
    ByteBuffer out(kManagementHeaderBytes + payload.size());
    support::put_be32(out.data(), kManagementMagic);
    support::put_be16(out.data() + 4U, kManagementVersion);
    support::put_be16(out.data() + 6U, static_cast<std::uint16_t>(op));
    support::put_be16(out.data() + 8U, static_cast<std::uint16_t>(status));
    support::put_be16(out.data() + 10U, 0U);
    support::put_be32(
        out.data() + 12U, static_cast<std::uint32_t>(payload.size()));
    support::put_be32(out.data() + 16U, 0U);
    if (!payload.empty()) {
        std::copy(
            payload.begin(),
            payload.end(),
            out.begin() + static_cast<std::ptrdiff_t>(kManagementHeaderBytes));
    }
    const std::uint32_t crc = persistence::crc32c(out);
    support::put_be32(out.data() + 16U, crc);
    return out;
}

[[nodiscard]] bool read_frame(
    const NativeSocket s,
    ManagementFrame& out,
    std::string& error) {
    std::array<std::byte, kManagementHeaderBytes> hdr{};
    if (!recv_exact(s, hdr)) {
        error = "failed reading management frame header";
        return false;
    }
    const std::uint32_t magic = support::get_be32(hdr.data());
    const std::uint16_t ver = support::get_be16(hdr.data() + 4U);
    const std::uint16_t raw_op = support::get_be16(hdr.data() + 6U);
    const std::uint16_t raw_status = support::get_be16(hdr.data() + 8U);
    const std::uint16_t reserved = support::get_be16(hdr.data() + 10U);
    const std::uint32_t length = support::get_be32(hdr.data() + 12U);
    const std::uint32_t expected_crc = support::get_be32(hdr.data() + 16U);

    if (magic != kManagementMagic || ver != kManagementVersion ||
        reserved != 0U || length > kMaximumManagementPayloadBytes ||
        raw_op < static_cast<std::uint16_t>(ManagementOp::GetStatus) ||
        raw_op > static_cast<std::uint16_t>(ManagementOp::RequestShutdown) ||
        raw_status >
            static_cast<std::uint16_t>(ManagementStatus::InternalError)) {
        error = "invalid management frame header";
        return false;
    }

    ByteBuffer full(kManagementHeaderBytes + length);
    std::copy(hdr.begin(), hdr.end(), full.begin());
    support::put_be32(full.data() + 16U, 0U);
    if (length > 0U &&
        !recv_exact(
            s,
            std::span<std::byte>{full}.subspan(
                kManagementHeaderBytes, length))) {
        error = "failed reading management frame payload";
        return false;
    }
    if (persistence::crc32c(full) != expected_crc) {
        error = "management frame CRC32C mismatch";
        return false;
    }
    out.op = static_cast<ManagementOp>(raw_op);
    out.status = static_cast<ManagementStatus>(raw_status);
    out.payload.assign(
        full.begin() + static_cast<std::ptrdiff_t>(kManagementHeaderBytes),
        full.end());
    return true;
}

void write_i64(CanonicalWriter& w, const std::int64_t value) {
    w.write_u64(static_cast<std::uint64_t>(value));
}

[[nodiscard]] std::int64_t read_i64(CanonicalReader& r) {
    return static_cast<std::int64_t>(r.read_u64());
}

void write_tuning_outcome(CanonicalWriter& w, const HostTuningOutcome& o) {
    w.write_u8(static_cast<std::uint8_t>(o.disposition));
    w.write_u32(o.requested_value);
    write_i64(w, static_cast<std::int64_t>(o.error_code));
    w.write_string(o.detail);
}

[[nodiscard]] HostTuningOutcome read_tuning_outcome(CanonicalReader& r) {
    HostTuningOutcome o;
    const auto disp = r.read_u8();
    if (disp > static_cast<std::uint8_t>(HostTuningDisposition::Degraded)) {
        throw ManagementIpcError("invalid HostTuningDisposition");
    }
    o.disposition = static_cast<HostTuningDisposition>(disp);
    o.requested_value = r.read_u32();
    o.error_code = static_cast<int>(read_i64(r));
    o.detail = r.read_string();
    return o;
}

void write_status_snapshot(
    CanonicalWriter& w,
    const ManagementStatusSnapshot& s) {
    w.write_u16(static_cast<std::uint16_t>(s.appliance_status));
    w.write_string(s.account_id);
    w.write_string(s.device_id);
    w.write_string(s.route_critical_hash_hex);
    w.write_string(s.ingress_endpoint);
    w.write_string(s.management_endpoint);
    w.write_bool(s.recovery_pending);
    w.write_bool(s.routing_enabled);
    w.write_bool(s.kill_switch_active);
    w.write_bool(s.failed);
    w.write_u64(s.rib_revision);
    w.write_u64(s.candidate_table_generation);
    w.write_u64(s.risk_generation);
    w.write_u64(s.last_ingress_sequence);
    w.write_u64(s.last_dispatch_attempt_id);
    w.write_u32(s.active_parents);
    w.write_u32(s.active_children);
    w.write_u32(s.ambiguous_children);
    w.write_u32(s.recovery_unreconciled_children);
    w.write_u64(static_cast<std::uint64_t>(s.execution_dedup_capacity));
    w.write_u64(static_cast<std::uint64_t>(s.execution_dedup_occupied));
    w.write_u64(static_cast<std::uint64_t>(s.execution_dedup_reserved));
    w.write_u64(s.execution_capacity_refusals);
    write_tuning_outcome(w, s.host_tuning.coordinator_affinity);
    write_tuning_outcome(w, s.host_tuning.io_affinity);
    write_tuning_outcome(w, s.host_tuning.socket_busy_poll);
}

[[nodiscard]] ManagementStatusSnapshot read_status_snapshot(CanonicalReader& r) {
    ManagementStatusSnapshot s;
    s.appliance_status =
        static_cast<protocol::sobp_v1::ApplianceStatus>(r.read_u16());
    s.account_id = r.read_string();
    s.device_id = r.read_string();
    s.route_critical_hash_hex = r.read_string();
    s.ingress_endpoint = r.read_string();
    s.management_endpoint = r.read_string();
    s.recovery_pending = r.read_bool();
    s.routing_enabled = r.read_bool();
    s.kill_switch_active = r.read_bool();
    s.failed = r.read_bool();
    s.rib_revision = r.read_u64();
    s.candidate_table_generation = r.read_u64();
    s.risk_generation = r.read_u64();
    s.last_ingress_sequence = r.read_u64();
    s.last_dispatch_attempt_id = r.read_u64();
    s.active_parents = r.read_u32();
    s.active_children = r.read_u32();
    s.ambiguous_children = r.read_u32();
    s.recovery_unreconciled_children = r.read_u32();
    s.execution_dedup_capacity = static_cast<std::size_t>(r.read_u64());
    s.execution_dedup_occupied = static_cast<std::size_t>(r.read_u64());
    s.execution_dedup_reserved = static_cast<std::size_t>(r.read_u64());
    s.execution_capacity_refusals = r.read_u64();
    s.host_tuning.coordinator_affinity = read_tuning_outcome(r);
    s.host_tuning.io_affinity = read_tuning_outcome(r);
    s.host_tuning.socket_busy_poll = read_tuning_outcome(r);
    return s;
}

void write_rational(CanonicalWriter& w, const RationalConversion& conv) {
    w.write_u64(conv.numerator());
    w.write_u64(conv.denominator());
}

[[nodiscard]] RationalConversion read_rational(CanonicalReader& r) {
    const auto num = r.read_u64();
    const auto den = r.read_u64();
    const auto conv = RationalConversion::create(num, den);
    if (!conv) {
        throw ManagementIpcError("invalid RationalConversion in IPC payload");
    }
    return *conv;
}

void write_route_config(CanonicalWriter& w, const RouteConfig& route) {
    w.write_u32(route.venue.value());
    w.write_u32(route.instrument.value());
    w.write_string(route.venue_name);
    w.write_string(route.canonical_symbol);
    w.write_string(route.wire_symbol);
    write_rational(w, route.price_conversion);
    write_rational(w, route.quantity_conversion);
    w.write_bool(route.capabilities.aggressive_ioc);
    w.write_bool(route.capabilities.passive_gtc);
    w.write_u64(route.allocation_cap.units);
    w.write_u32(route.aggressive_priority);
    w.write_u32(route.passive_priority);
    w.write_u64(route.configured_latency_ns);
    w.write_u8(static_cast<std::uint8_t>(route.admin_state));
}

[[nodiscard]] RouteConfig read_route_config(CanonicalReader& r) {
    RouteConfig route;
    route.venue = VenueId{r.read_u32()};
    route.instrument = InstrumentId{r.read_u32()};
    route.venue_name = r.read_string();
    route.canonical_symbol = r.read_string();
    route.wire_symbol = r.read_string();
    route.price_conversion = read_rational(r);
    route.quantity_conversion = read_rational(r);
    route.capabilities.aggressive_ioc = r.read_bool();
    route.capabilities.passive_gtc = r.read_bool();
    route.allocation_cap = Quantity{r.read_u64()};
    route.aggressive_priority = r.read_u32();
    route.passive_priority = r.read_u32();
    route.configured_latency_ns = r.read_u64();
    route.admin_state = static_cast<AdminState>(r.read_u8());
    return route;
}

void write_candidate_set(CanonicalWriter& w, const CandidateSet& set) {
    w.write_u32(set.instrument.value());
    w.write_string(set.canonical_symbol);
    w.write_u32(static_cast<std::uint32_t>(set.candidates.size()));
    for (const auto& c : set.candidates) {
        w.write_u32(c.venue.value());
        w.write_string(c.venue_name);
        w.write_string(c.wire_symbol);
        write_rational(w, c.price_conversion);
        write_rational(w, c.quantity_conversion);
        w.write_bool(c.capabilities.aggressive_ioc);
        w.write_bool(c.capabilities.passive_gtc);
        w.write_u64(c.allocation_cap.units);
        w.write_u32(c.aggressive_priority);
        w.write_u32(c.passive_priority);
        w.write_u64(c.configured_latency_ns);
        w.write_u8(static_cast<std::uint8_t>(c.admin_state));
    }
}

[[nodiscard]] CandidateSet read_candidate_set(CanonicalReader& r) {
    CandidateSet set;
    set.instrument = InstrumentId{r.read_u32()};
    set.canonical_symbol = r.read_string();
    const std::uint32_t count = r.read_u32();
    set.candidates.reserve(count);
    for (std::uint32_t i = 0U; i < count; ++i) {
        CandidateHandle c;
        c.venue = VenueId{r.read_u32()};
        c.venue_name = r.read_string();
        c.wire_symbol = r.read_string();
        c.price_conversion = read_rational(r);
        c.quantity_conversion = read_rational(r);
        c.capabilities.aggressive_ioc = r.read_bool();
        c.capabilities.passive_gtc = r.read_bool();
        c.allocation_cap = Quantity{r.read_u64()};
        c.aggressive_priority = r.read_u32();
        c.passive_priority = r.read_u32();
        c.configured_latency_ns = r.read_u64();
        c.admin_state = static_cast<AdminState>(r.read_u8());
        set.candidates.push_back(std::move(c));
    }
    return set;
}

void write_parent_order(CanonicalWriter& w, const ParentOrder& o) {
    w.write_u64(o.id.value());
    w.write_u32(o.instrument.value());
    w.write_u8(static_cast<std::uint8_t>(o.side));
    w.write_u64(o.quantity.units);
    write_i64(w, o.limit_price.units);
    w.write_u8(static_cast<std::uint8_t>(o.intent));
}

[[nodiscard]] ParentOrder read_parent_order(CanonicalReader& r) {
    ParentOrder o;
    o.id = ParentOrderId{r.read_u64()};
    o.instrument = InstrumentId{r.read_u32()};
    o.side = static_cast<Side>(r.read_u8());
    o.quantity = Quantity{r.read_u64()};
    o.limit_price = Price{read_i64(r)};
    o.intent = static_cast<RoutingIntent>(r.read_u8());
    return o;
}

void write_inspect_snapshot(
    CanonicalWriter& w,
    const ManagementInspectSnapshot& snap) {
    write_status_snapshot(w, snap.status);
    const auto& rc = snap.router;
    w.write_u64(rc.observation_time_ns);
    w.write_u64(rc.last_ingress_sequence);
    w.write_u64(rc.last_dispatch_attempt_id);
    w.write_u64(rc.rib_revision);
    w.write_u64(rc.candidate_table_generation);
    w.write_u64(rc.candidate_table_source_rib_revision);
    w.write_u64(rc.risk_generation);
    w.write_bool(rc.recovery_pending);
    w.write_u64(static_cast<std::uint64_t>(rc.recovery_unreconciled_children));
    w.write_bool(rc.routing_enabled);
    w.write_bool(rc.kill_switch);
    w.write_bool(rc.failed);
    w.write_u64(static_cast<std::uint64_t>(rc.execution_dedup_capacity));
    w.write_u64(static_cast<std::uint64_t>(rc.execution_dedup_occupied));
    w.write_u64(static_cast<std::uint64_t>(rc.execution_dedup_reserved));
    w.write_u64(rc.execution_capacity_refusals);

    w.write_u32(static_cast<std::uint32_t>(rc.rib_routes.size()));
    for (const auto& route : rc.rib_routes) {
        write_route_config(w, route);
    }

    w.write_u32(static_cast<std::uint32_t>(rc.fib_entries.size()));
    for (const auto& entry : rc.fib_entries) {
        write_candidate_set(w, entry);
    }

    w.write_u32(static_cast<std::uint32_t>(rc.instruments.size()));
    for (const auto& inst : rc.instruments) {
        w.write_u32(inst.instrument.value());
        w.write_string(inst.canonical_symbol);
        w.write_u8(static_cast<std::uint8_t>(inst.algorithm));
        w.write_bool(inst.risk.allowed);
        w.write_u64(inst.risk.maximum_parent_quantity.units);
        w.write_u64(inst.risk.maximum_child_quantity.units);
        w.write_u64(inst.risk.maximum_parent_notional.units);
        w.write_u64(inst.risk.maximum_child_notional.units);
        write_i64(w, inst.risk.minimum_price.units);
        write_i64(w, inst.risk.maximum_price.units);
        w.write_u64(inst.risk.maximum_open_parents);
        w.write_u64(inst.risk.maximum_open_children);
        w.write_u64(inst.risk.maximum_gross_outstanding.units);
        w.write_u64(inst.gross_outstanding.units);
        w.write_u64(inst.open_parents);
        w.write_u64(inst.open_children);
    }

    w.write_u32(static_cast<std::uint32_t>(rc.venues.size()));
    for (const auto& v : rc.venues) {
        w.write_u32(v.venue.value());
        w.write_string(v.name);
        w.write_u8(static_cast<std::uint8_t>(v.configured_admin_state));
        w.write_u8(static_cast<std::uint8_t>(v.active_rib_admin_state));
        w.write_bool(v.risk.allowed);
        w.write_u64(v.risk.maximum_outstanding.units);
        w.write_u64(v.outstanding.units);
        w.write_bool(v.session_published);
        w.write_u64(v.session_epoch);
        w.write_u8(static_cast<std::uint8_t>(v.coordinator_order_entry_state));
        w.write_u64(static_cast<std::uint64_t>(v.pending_normal_egress));
        w.write_u64(static_cast<std::uint64_t>(v.pending_cancel_egress));
        w.write_u64(
            static_cast<std::uint64_t>(v.available_normal_egress_credits));
        w.write_u64(
            static_cast<std::uint64_t>(v.available_cancel_egress_credits));
    }

    w.write_u32(static_cast<std::uint32_t>(rc.adjacency_slots.size()));
    for (const auto& adj : rc.adjacency_slots) {
        w.write_u32(adj.instrument.value());
        w.write_u32(adj.venue.value());
        w.write_u64(adj.adjacency_generation);
        w.write_u64(adj.source_health_generation);
        w.write_u8(static_cast<std::uint8_t>(adj.market_data_state));
        w.write_u8(static_cast<std::uint8_t>(adj.order_entry_state));
        w.write_u8(static_cast<std::uint8_t>(adj.egress_state));
        w.write_u8(static_cast<std::uint8_t>(adj.instrument_state));
        w.write_bool(adj.has_book);
        w.write_bool(adj.source_healthy);
        w.write_bool(adj.fresh);
        w.write_bool(adj.session_intervened);
        w.write_bool(adj.risk_allowed);
        w.write_u64(adj.book_recovery_generation);
        w.write_u64(adj.book_next_sequence);
        w.write_u64(static_cast<std::uint64_t>(adj.bid_count));
        w.write_u64(static_cast<std::uint64_t>(adj.ask_count));
        write_i64(w, adj.best_bid_price.units);
        w.write_u64(adj.best_bid_quantity.units);
        write_i64(w, adj.best_ask_price.units);
        w.write_u64(adj.best_ask_quantity.units);
        const std::size_t capped_bids =
            std::min(adj.bid_count, md::kMaxDepthLevels);
        for (std::size_t li = 0U; li < capped_bids; ++li) {
            write_i64(w, adj.bids[li].price.units);
            w.write_u64(adj.bids[li].quantity.units);
            w.write_u32(adj.bids[li].order_count);
        }
        const std::size_t capped_asks =
            std::min(adj.ask_count, md::kMaxDepthLevels);
        for (std::size_t li = 0U; li < capped_asks; ++li) {
            write_i64(w, adj.asks[li].price.units);
            w.write_u64(adj.asks[li].quantity.units);
            w.write_u32(adj.asks[li].order_count);
        }
        w.write_u32(adj.normal_tx_credits);
        w.write_u32(adj.cancel_reserved_tx_credits);
    }

    w.write_u32(static_cast<std::uint32_t>(rc.parents.size()));
    for (const auto& p : rc.parents) {
        write_parent_order(w, p.order);
        w.write_u64(p.revision);
        w.write_u64(p.requested_total.units);
        w.write_u64(p.cumulative_filled.units);
        w.write_u64(p.explicit_remainder.units);
        w.write_u8(static_cast<std::uint8_t>(p.state));
        w.write_u32(static_cast<std::uint32_t>(p.children.size()));
        for (const auto child_id : p.children) {
            w.write_u64(child_id.value());
        }
        w.write_bool(p.pending_replace.has_value());
        if (p.pending_replace.has_value()) {
            w.write_u64(p.pending_replace->id.value());
            w.write_u64(p.pending_replace->new_total_quantity.units);
            write_i64(w, p.pending_replace->new_limit_price.units);
        }
    }

    w.write_u32(static_cast<std::uint32_t>(rc.children.size()));
    for (const auto& c : rc.children) {
        w.write_u64(c.id.value());
        w.write_u64(c.parent.value());
        w.write_u64(c.parent_revision);
        w.write_u32(c.venue.value());
        w.write_u64(c.session_epoch);
        w.write_string(c.wire_order_id);
        w.write_u64(c.ordered.units);
        w.write_u64(c.filled.units);
        write_i64(w, c.limit_price.units);
        w.write_u8(static_cast<std::uint8_t>(c.state));
        w.write_u64(c.risk_reservation.units);
        w.write_bool(c.active_dispatch_attempt.has_value());
        if (c.active_dispatch_attempt.has_value()) {
            w.write_u8(
                static_cast<std::uint8_t>(c.active_dispatch_attempt->kind));
            w.write_u64(c.active_dispatch_attempt->attempt_id);
            w.write_u32(c.active_dispatch_attempt->venue.value());
            w.write_u64(c.active_dispatch_attempt->session_epoch);
            w.write_string(c.active_dispatch_attempt->wire_order_id);
        }
        w.write_u64(c.venue_ordered.units);
        write_i64(w, c.venue_limit_price.units);
        write_rational(w, c.price_conversion);
        write_rational(w, c.quantity_conversion);
        w.write_u32(c.wire_profile.venue.value());
        w.write_u32(c.wire_profile.profile.value());
        w.write_string(c.wire_profile.profile_name);
        w.write_string(c.wire_profile.session_identity);
        w.write_string(c.wire_profile.dictionary_identity);
        w.write_string(c.wire_profile.sender_comp_id);
        w.write_string(c.wire_profile.target_comp_id);
        w.write_string(c.cancel_wire_order_id);
    }

    w.write_u32(static_cast<std::uint32_t>(snap.venue_adapters.size()));
    for (const auto& va : snap.venue_adapters) {
        w.write_u32(va.venue.value());
        w.write_string(va.name);
        w.write_bool(va.feed_ready);
        w.write_bool(va.order_entry_ready);
        w.write_bool(va.failed_closed);
        w.write_u8(static_cast<std::uint8_t>(va.adapter_market_data_state));
        w.write_u8(static_cast<std::uint8_t>(va.adapter_order_entry_state));
        w.write_u64(va.adjacency_generation);
        w.write_u64(va.new_dispatches);
        w.write_u64(va.cancel_dispatches);
        w.write_u16(va.local_udp_port);
        w.write_string(va.last_error_detail);
    }
}

[[nodiscard]] ManagementInspectSnapshot read_inspect_snapshot(
    CanonicalReader& r) {
    ManagementInspectSnapshot snap;
    snap.status = read_status_snapshot(r);
    auto& rc = snap.router;
    rc.observation_time_ns = r.read_u64();
    rc.last_ingress_sequence = r.read_u64();
    rc.last_dispatch_attempt_id = r.read_u64();
    rc.rib_revision = r.read_u64();
    rc.candidate_table_generation = r.read_u64();
    rc.candidate_table_source_rib_revision = r.read_u64();
    rc.risk_generation = r.read_u64();
    rc.recovery_pending = r.read_bool();
    rc.recovery_unreconciled_children =
        static_cast<std::size_t>(r.read_u64());
    rc.routing_enabled = r.read_bool();
    rc.kill_switch = r.read_bool();
    rc.failed = r.read_bool();
    rc.execution_dedup_capacity = static_cast<std::size_t>(r.read_u64());
    rc.execution_dedup_occupied = static_cast<std::size_t>(r.read_u64());
    rc.execution_dedup_reserved = static_cast<std::size_t>(r.read_u64());
    rc.execution_capacity_refusals = r.read_u64();

    const std::uint32_t route_count = r.read_u32();
    rc.rib_routes.reserve(route_count);
    for (std::uint32_t i = 0U; i < route_count; ++i) {
        rc.rib_routes.push_back(read_route_config(r));
    }

    const std::uint32_t fib_count = r.read_u32();
    rc.fib_entries.reserve(fib_count);
    for (std::uint32_t i = 0U; i < fib_count; ++i) {
        rc.fib_entries.push_back(read_candidate_set(r));
    }

    const std::uint32_t inst_count = r.read_u32();
    rc.instruments.reserve(inst_count);
    for (std::uint32_t i = 0U; i < inst_count; ++i) {
        InstrumentControlSnapshot inst;
        inst.instrument = InstrumentId{r.read_u32()};
        inst.canonical_symbol = r.read_string();
        inst.algorithm = static_cast<RoutingAlgorithm>(r.read_u8());
        inst.risk.instrument = inst.instrument;
        inst.risk.allowed = r.read_bool();
        inst.risk.maximum_parent_quantity = Quantity{r.read_u64()};
        inst.risk.maximum_child_quantity = Quantity{r.read_u64()};
        inst.risk.maximum_parent_notional = Notional{r.read_u64()};
        inst.risk.maximum_child_notional = Notional{r.read_u64()};
        inst.risk.minimum_price = Price{read_i64(r)};
        inst.risk.maximum_price = Price{read_i64(r)};
        inst.risk.maximum_open_parents = r.read_u64();
        inst.risk.maximum_open_children = r.read_u64();
        inst.risk.maximum_gross_outstanding = Quantity{r.read_u64()};
        inst.gross_outstanding = Quantity{r.read_u64()};
        inst.open_parents = r.read_u64();
        inst.open_children = r.read_u64();
        rc.instruments.push_back(std::move(inst));
    }

    const std::uint32_t venue_count = r.read_u32();
    rc.venues.reserve(venue_count);
    for (std::uint32_t i = 0U; i < venue_count; ++i) {
        VenueControlSnapshot v;
        v.venue = VenueId{r.read_u32()};
        v.name = r.read_string();
        v.configured_admin_state = static_cast<AdminState>(r.read_u8());
        v.active_rib_admin_state = static_cast<AdminState>(r.read_u8());
        v.risk.venue = v.venue;
        v.risk.allowed = r.read_bool();
        v.risk.maximum_outstanding = Quantity{r.read_u64()};
        v.outstanding = Quantity{r.read_u64()};
        v.session_published = r.read_bool();
        v.session_epoch = r.read_u64();
        v.coordinator_order_entry_state =
            static_cast<OrderEntryState>(r.read_u8());
        v.pending_normal_egress = static_cast<std::size_t>(r.read_u64());
        v.pending_cancel_egress = static_cast<std::size_t>(r.read_u64());
        v.available_normal_egress_credits =
            static_cast<std::size_t>(r.read_u64());
        v.available_cancel_egress_credits =
            static_cast<std::size_t>(r.read_u64());
        rc.venues.push_back(std::move(v));
    }

    const std::uint32_t adj_count = r.read_u32();
    rc.adjacency_slots.reserve(adj_count);
    for (std::uint32_t i = 0U; i < adj_count; ++i) {
        ForwardingAdjacencySlotSnapshot adj;
        adj.instrument = InstrumentId{r.read_u32()};
        adj.venue = VenueId{r.read_u32()};
        adj.adjacency_generation = r.read_u64();
        adj.source_health_generation = r.read_u64();
        adj.market_data_state = static_cast<MarketDataState>(r.read_u8());
        adj.order_entry_state = static_cast<OrderEntryState>(r.read_u8());
        adj.egress_state = static_cast<EgressState>(r.read_u8());
        adj.instrument_state = static_cast<InstrumentState>(r.read_u8());
        adj.has_book = r.read_bool();
        adj.source_healthy = r.read_bool();
        adj.fresh = r.read_bool();
        adj.session_intervened = r.read_bool();
        adj.risk_allowed = r.read_bool();
        adj.book_recovery_generation = r.read_u64();
        adj.book_next_sequence = r.read_u64();
        adj.bid_count = static_cast<std::size_t>(r.read_u64());
        adj.ask_count = static_cast<std::size_t>(r.read_u64());
        adj.best_bid_price = Price{read_i64(r)};
        adj.best_bid_quantity = Quantity{r.read_u64()};
        adj.best_ask_price = Price{read_i64(r)};
        adj.best_ask_quantity = Quantity{r.read_u64()};
        if (adj.bid_count > md::kMaxDepthLevels ||
            adj.ask_count > md::kMaxDepthLevels) {
            throw ManagementIpcError(
                "adjacency book depth exceeds kMaxDepthLevels");
        }
        for (std::size_t li = 0U; li < adj.bid_count; ++li) {
            adj.bids[li].price = Price{read_i64(r)};
            adj.bids[li].quantity = Quantity{r.read_u64()};
            adj.bids[li].order_count = r.read_u32();
        }
        for (std::size_t li = 0U; li < adj.ask_count; ++li) {
            adj.asks[li].price = Price{read_i64(r)};
            adj.asks[li].quantity = Quantity{r.read_u64()};
            adj.asks[li].order_count = r.read_u32();
        }
        adj.normal_tx_credits = r.read_u32();
        adj.cancel_reserved_tx_credits = r.read_u32();
        rc.adjacency_slots.push_back(adj);
    }

    const std::uint32_t parent_count = r.read_u32();
    rc.parents.reserve(parent_count);
    for (std::uint32_t i = 0U; i < parent_count; ++i) {
        ParentSnapshot p;
        p.order = read_parent_order(r);
        p.revision = r.read_u64();
        p.requested_total = Quantity{r.read_u64()};
        p.cumulative_filled = Quantity{r.read_u64()};
        p.explicit_remainder = Quantity{r.read_u64()};
        p.state = static_cast<ParentState>(r.read_u8());
        const std::uint32_t children_count = r.read_u32();
        p.children.reserve(children_count);
        for (std::uint32_t ci = 0U; ci < children_count; ++ci) {
            p.children.push_back(ChildOrderId{r.read_u64()});
        }
        if (r.read_bool()) {
            ParentReplace repl;
            repl.id = ParentOrderId{r.read_u64()};
            repl.new_total_quantity = Quantity{r.read_u64()};
            repl.new_limit_price = Price{read_i64(r)};
            p.pending_replace = repl;
        }
        rc.parents.push_back(std::move(p));
    }

    const std::uint32_t child_count = r.read_u32();
    rc.children.reserve(child_count);
    for (std::uint32_t i = 0U; i < child_count; ++i) {
        ChildSnapshot c;
        c.id = ChildOrderId{r.read_u64()};
        c.parent = ParentOrderId{r.read_u64()};
        c.parent_revision = r.read_u64();
        c.venue = VenueId{r.read_u32()};
        c.session_epoch = r.read_u64();
        c.wire_order_id = r.read_string();
        c.ordered = Quantity{r.read_u64()};
        c.filled = Quantity{r.read_u64()};
        c.limit_price = Price{read_i64(r)};
        c.state = static_cast<ChildState>(r.read_u8());
        c.risk_reservation = Quantity{r.read_u64()};
        if (r.read_bool()) {
            DispatchAttemptSnapshot attempt;
            attempt.kind =
                static_cast<adapters::DispatchAttemptKind>(r.read_u8());
            attempt.attempt_id = r.read_u64();
            attempt.venue = VenueId{r.read_u32()};
            attempt.session_epoch = r.read_u64();
            attempt.wire_order_id = r.read_string();
            c.active_dispatch_attempt = std::move(attempt);
        }
        c.venue_ordered = Quantity{r.read_u64()};
        c.venue_limit_price = Price{read_i64(r)};
        c.price_conversion = read_rational(r);
        c.quantity_conversion = read_rational(r);
        c.wire_profile.venue = VenueId{r.read_u32()};
        c.wire_profile.profile = ProfileId{r.read_u32()};
        c.wire_profile.profile_name = r.read_string();
        c.wire_profile.session_identity = r.read_string();
        c.wire_profile.dictionary_identity = r.read_string();
        c.wire_profile.sender_comp_id = r.read_string();
        c.wire_profile.target_comp_id = r.read_string();
        c.cancel_wire_order_id = r.read_string();
        rc.children.push_back(std::move(c));
    }

    const std::uint32_t adapter_count = r.read_u32();
    snap.venue_adapters.reserve(adapter_count);
    for (std::uint32_t i = 0U; i < adapter_count; ++i) {
        VenueLiveReadinessSnapshot va;
        va.venue = VenueId{r.read_u32()};
        va.name = r.read_string();
        va.feed_ready = r.read_bool();
        va.order_entry_ready = r.read_bool();
        va.failed_closed = r.read_bool();
        va.adapter_market_data_state =
            static_cast<MarketDataState>(r.read_u8());
        va.adapter_order_entry_state =
            static_cast<OrderEntryState>(r.read_u8());
        va.adjacency_generation = r.read_u64();
        va.new_dispatches = r.read_u64();
        va.cancel_dispatches = r.read_u64();
        va.local_udp_port = r.read_u16();
        va.last_error_detail = r.read_string();
        snap.venue_adapters.push_back(std::move(va));
    }
    return snap;
}

void write_admin_result(CanonicalWriter& w, const ManagementAdminResult& res) {
    w.write_u8(static_cast<std::uint8_t>(res.receipt.status));
    w.write_u64(res.receipt.ingress_sequence);
    w.write_u64(res.receipt.journal_record_id);
    w.write_u8(static_cast<std::uint8_t>(res.receipt.error));
    w.write_bool(res.receipt.idempotent_replay);
    w.write_u64(res.rib_revision);
    w.write_u64(res.candidate_table_generation);
    w.write_bool(res.kill_switch_active);
    w.write_bool(res.routing_enabled);
    w.write_string(res.detail);
}

[[nodiscard]] ManagementAdminResult read_admin_result(CanonicalReader& r) {
    ManagementAdminResult res;
    res.receipt.status = static_cast<CommandStatus>(r.read_u8());
    res.receipt.ingress_sequence = r.read_u64();
    res.receipt.journal_record_id = r.read_u64();
    res.receipt.error = static_cast<CommandError>(r.read_u8());
    res.receipt.idempotent_replay = r.read_bool();
    res.rib_revision = r.read_u64();
    res.candidate_table_generation = r.read_u64();
    res.kill_switch_active = r.read_bool();
    res.routing_enabled = r.read_bool();
    res.detail = r.read_string();
    return res;
}

[[nodiscard]] NativeSocket connect_loopback(
    const std::string_view endpoint,
    const std::chrono::milliseconds timeout) {
    const auto parsed = parse_endpoint(endpoint);
    if (parsed.port == 0U) {
        throw ManagementIpcError("management client port must be nonzero");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(parsed.port);
    if (::inet_pton(AF_INET, parsed.host.c_str(), &addr.sin_addr) != 1) {
        throw ManagementIpcError(
            "invalid IPv4 management host: " + parsed.host);
    }
    const NativeSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) {
        throw ManagementIpcError(
            "failed creating management socket: " +
            std::to_string(last_socket_error()));
    }
    set_socket_timeout(s, timeout);
    if (::connect(
            s,
            reinterpret_cast<const sockaddr*>(&addr),
            static_cast<int>(sizeof(addr))) != 0) {
        const int err = last_socket_error();
        close_socket(s);
        throw ManagementIpcError(
            "failed connecting to management endpoint " +
            std::string{endpoint} + " (error " + std::to_string(err) + ")");
    }
    return s;
}

[[nodiscard]] ManagementFrame perform_rpc(
    const std::string_view endpoint,
    const std::chrono::milliseconds timeout,
    const ManagementOp op,
    const std::span<const std::byte> request_payload) {
    WinsockGuard winsock;
    const NativeSocket s = connect_loopback(endpoint, timeout);
    try {
        const ByteBuffer encoded =
            encode_frame(op, ManagementStatus::Ok, request_payload);
        if (!send_all(s, encoded)) {
            throw ManagementIpcError("failed sending management request");
        }
        ManagementFrame response;
        std::string err;
        if (!read_frame(s, response, err)) {
            throw ManagementIpcError("management response error: " + err);
        }
        close_socket(s);
        if (response.op != op) {
            throw ManagementIpcError("management response op mismatch");
        }
        if (response.status != ManagementStatus::Ok &&
            response.status != ManagementStatus::Rejected) {
            std::string detail = "management request failed";
            try {
                CanonicalReader reader(response.payload);
                detail = reader.read_string();
            } catch (...) {
            }
            throw ManagementIpcError(detail);
        }
        return response;
    } catch (...) {
        close_socket(s);
        throw;
    }
}

}  // namespace

struct ManagementServer::Impl final {
    WinsockGuard winsock;
    std::string requested_endpoint;
    IManagementHandler& handler;
    mutable std::mutex socket_mutex;
    NativeSocket listen_socket{kInvalidSocket};
    std::atomic<bool> running_flag{false};
    std::atomic<bool> stop_flag{false};
    std::atomic<std::uint16_t> actual_port{0U};
    std::string actual_host;
    std::thread worker;

    Impl(std::string endpoint, IManagementHandler& h)
        : requested_endpoint(std::move(endpoint)), handler(h) {}

    ~Impl() { stop(); }

    void start() {
        bool expected = false;
        if (!running_flag.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            return;
        }
        stop_flag.store(false, std::memory_order_release);
        const auto parsed = parse_endpoint(requested_endpoint);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(parsed.port);
        if (::inet_pton(AF_INET, parsed.host.c_str(), &addr.sin_addr) != 1) {
            running_flag.store(false, std::memory_order_release);
            throw ManagementIpcError(
                "invalid management bind host: " + parsed.host);
        }

        const NativeSocket sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == kInvalidSocket) {
            running_flag.store(false, std::memory_order_release);
            throw ManagementIpcError("failed creating management listen socket");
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
        if (::bind(
                sock,
                reinterpret_cast<const sockaddr*>(&addr),
                static_cast<int>(sizeof(addr))) != 0) {
            const int err = last_socket_error();
            close_socket(sock);
            running_flag.store(false, std::memory_order_release);
            throw ManagementIpcError(
                "failed binding management endpoint " + requested_endpoint +
                " (error " + std::to_string(err) + ")");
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
            throw ManagementIpcError("getsockname failed on management socket");
        }
        if (::listen(sock, 16) != 0) {
            close_socket(sock);
            running_flag.store(false, std::memory_order_release);
            throw ManagementIpcError("listen failed on management socket");
        }
        actual_host = parsed.host;
        actual_port.store(ntohs(bound.sin_port), std::memory_order_release);
        {
            std::lock_guard lock(socket_mutex);
            listen_socket = sock;
        }
        worker = std::thread([this] { accept_loop(); });
    }

    void stop() noexcept {
        stop_flag.store(true, std::memory_order_release);
        NativeSocket sock = kInvalidSocket;
        {
            std::lock_guard lock(socket_mutex);
            sock = std::exchange(listen_socket, kInvalidSocket);
        }
        if (sock != kInvalidSocket) {
            shutdown_socket(sock);
            close_socket(sock);
        }
        if (worker.joinable()) {
            worker.join();
        }
        running_flag.store(false, std::memory_order_release);
    }

    void handle_client(const NativeSocket client) noexcept {
        set_socket_timeout(client, std::chrono::milliseconds{2'000});
        ManagementFrame request;
        std::string err;
        if (!read_frame(client, request, err)) {
            return;
        }
        bool trigger_shutdown = false;
        ByteBuffer response_bytes;
        try {
            CanonicalReader reader(request.payload);
            CanonicalWriter writer;
            ManagementStatus status = ManagementStatus::Ok;
            switch (request.op) {
                case ManagementOp::GetStatus: {
                    reader.require_end();
                    write_status_snapshot(writer, handler.handle_get_status());
                    break;
                }
                case ManagementOp::InspectRouter: {
                    reader.require_end();
                    write_inspect_snapshot(
                        writer, handler.handle_inspect_router());
                    break;
                }
                case ManagementOp::SetVenueAdmin: {
                    const VenueId venue{reader.read_u32()};
                    const std::uint8_t raw_state = reader.read_u8();
                    reader.require_end();
                    if (!venue ||
                        (raw_state != static_cast<std::uint8_t>(AdminState::Up) &&
                         raw_state !=
                             static_cast<std::uint8_t>(AdminState::Down))) {
                        CanonicalWriter bad;
                        bad.write_string("invalid venue or admin state");
                        response_bytes = encode_frame(
                            request.op, ManagementStatus::BadRequest, bad.bytes());
                        (void)send_all(client, response_bytes);
                        return;
                    }
                    const auto result = handler.handle_set_venue_admin(
                        venue, static_cast<AdminState>(raw_state));
                    status = result.receipt.accepted()
                                 ? ManagementStatus::Ok
                                 : ManagementStatus::Rejected;
                    write_admin_result(writer, result);
                    break;
                }
                case ManagementOp::SetKillSwitch: {
                    const bool active = reader.read_bool();
                    std::string reason = reader.read_string();
                    reader.require_end();
                    const auto result = handler.handle_set_kill_switch(
                        active, std::move(reason));
                    status = result.receipt.accepted()
                                 ? ManagementStatus::Ok
                                 : ManagementStatus::Rejected;
                    write_admin_result(writer, result);
                    break;
                }
                case ManagementOp::RequestShutdown: {
                    reader.require_end();
                    writer.write_bool(true);
                    trigger_shutdown = true;
                    break;
                }
            }
            response_bytes = encode_frame(request.op, status, writer.bytes());
        } catch (const persistence::PersistenceError& ex) {
            try {
                CanonicalWriter bad;
                bad.write_string(ex.what());
                response_bytes = encode_frame(
                    request.op, ManagementStatus::BadRequest, bad.bytes());
            } catch (...) {
                return;
            }
        } catch (const std::exception& ex) {
            try {
                CanonicalWriter fail;
                fail.write_string(ex.what());
                response_bytes = encode_frame(
                    request.op, ManagementStatus::InternalError, fail.bytes());
            } catch (...) {
                return;
            }
        } catch (...) {
            return;
        }
        (void)send_all(client, response_bytes);
        if (trigger_shutdown) {
            try {
                handler.handle_request_shutdown();
            } catch (...) {
            }
        }
    }

    void accept_loop() noexcept {
        while (!stop_flag.load(std::memory_order_acquire)) {
            NativeSocket sock = kInvalidSocket;
            {
                std::lock_guard lock(socket_mutex);
                sock = listen_socket;
            }
            if (sock == kInvalidSocket) {
                break;
            }
            const NativeSocket client = ::accept(sock, nullptr, nullptr);
            if (client == kInvalidSocket) {
                if (stop_flag.load(std::memory_order_acquire)) {
                    break;
                }
                continue;
            }
            handle_client(client);
            shutdown_socket(client);
            close_socket(client);
        }
    }
};

ManagementServer::ManagementServer(
    std::string listen_endpoint,
    IManagementHandler& handler)
    : impl_(std::make_unique<Impl>(std::move(listen_endpoint), handler)) {}

ManagementServer::~ManagementServer() = default;

void ManagementServer::start() { impl_->start(); }
void ManagementServer::stop() noexcept { impl_->stop(); }
bool ManagementServer::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}
std::uint16_t ManagementServer::bound_port() const noexcept {
    return impl_->actual_port.load(std::memory_order_acquire);
}
std::string ManagementServer::bound_endpoint() const {
    const auto port = bound_port();
    if (port == 0U || impl_->actual_host.empty()) {
        return impl_->requested_endpoint;
    }
    return impl_->actual_host + ":" + std::to_string(port);
}

ManagementClient::ManagementClient(
    std::string endpoint,
    const std::chrono::milliseconds timeout)
    : endpoint_(std::move(endpoint)), timeout_(timeout) {}

ManagementStatusSnapshot ManagementClient::get_status() const {
    const auto resp = perform_rpc(
        endpoint_, timeout_, ManagementOp::GetStatus, {});
    CanonicalReader reader(resp.payload);
    auto out = read_status_snapshot(reader);
    reader.require_end();
    return out;
}

ManagementInspectSnapshot ManagementClient::inspect_router() const {
    const auto resp = perform_rpc(
        endpoint_, timeout_, ManagementOp::InspectRouter, {});
    CanonicalReader reader(resp.payload);
    auto out = read_inspect_snapshot(reader);
    reader.require_end();
    return out;
}

ManagementAdminResult ManagementClient::set_venue_admin(
    const VenueId venue,
    const AdminState state) const {
    CanonicalWriter req;
    req.write_u32(venue.value());
    req.write_u8(static_cast<std::uint8_t>(state));
    const auto resp = perform_rpc(
        endpoint_, timeout_, ManagementOp::SetVenueAdmin, req.bytes());
    CanonicalReader reader(resp.payload);
    auto out = read_admin_result(reader);
    reader.require_end();
    return out;
}

ManagementAdminResult ManagementClient::set_kill_switch(
    const bool active,
    const std::string_view reason) const {
    CanonicalWriter req;
    req.write_bool(active);
    req.write_string(reason);
    const auto resp = perform_rpc(
        endpoint_, timeout_, ManagementOp::SetKillSwitch, req.bytes());
    CanonicalReader reader(resp.payload);
    auto out = read_admin_result(reader);
    reader.require_end();
    return out;
}

void ManagementClient::request_shutdown() const {
    const auto resp = perform_rpc(
        endpoint_, timeout_, ManagementOp::RequestShutdown, {});
    CanonicalReader reader(resp.payload);
    (void)reader.read_bool();
    reader.require_end();
}

}  // namespace sorx::appliance
