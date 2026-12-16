#ifdef NDEBUG
#undef NDEBUG
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "sorx/appliance/management_ipc.hpp"
#include "sorx/appliance/sobp_server.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifndef SORX_DAEMON_EXECUTABLE
#error "SORX_DAEMON_EXECUTABLE must point to the compiled sorxd binary"
#endif

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace wire = sorx::protocol::sobp_v1;

using sorx::appliance::ManagementClient;
using sorx::appliance::SobpClient;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
void close_sock(const NativeSocket s) noexcept {
    if (s != kInvalidSocket) {
        (void)::closesocket(s);
    }
}
void shutdown_sock(const NativeSocket s) noexcept {
    if (s != kInvalidSocket) {
        (void)::shutdown(s, SD_BOTH);
    }
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
void close_sock(const NativeSocket s) noexcept {
    if (s >= 0) {
        (void)::close(s);
    }
}
void shutdown_sock(const NativeSocket s) noexcept {
    if (s >= 0) {
        (void)::shutdown(s, SHUT_RDWR);
    }
}
#endif

class WinsockScope final {
public:
    WinsockScope() {
#ifdef _WIN32
        WSADATA d{};
        assert(::WSAStartup(MAKEWORD(2, 2), &d) == 0);
#endif
    }
    ~WinsockScope() {
#ifdef _WIN32
        (void)::WSACleanup();
#endif
    }
};

[[nodiscard]] std::uint16_t pick_free_tcp_port() {
    const NativeSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(s != kInvalidSocket);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(
               s,
               reinterpret_cast<const sockaddr*>(&addr),
               static_cast<int>(sizeof(addr))) == 0);
#ifdef _WIN32
    int len = static_cast<int>(sizeof(addr));
#else
    socklen_t len = static_cast<socklen_t>(sizeof(addr));
#endif
    assert(::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::uint16_t port = ntohs(addr.sin_port);
    close_sock(s);
    assert(port != 0U);
    return port;
}

[[nodiscard]] std::uint16_t pick_free_udp_port() {
    const NativeSocket s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(s != kInvalidSocket);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(::bind(
               s,
               reinterpret_cast<const sockaddr*>(&addr),
               static_cast<int>(sizeof(addr))) == 0);
#ifdef _WIN32
    int len = static_cast<int>(sizeof(addr));
#else
    socklen_t len = static_cast<socklen_t>(sizeof(addr));
#endif
    assert(::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::uint16_t port = ntohs(addr.sin_port);
    close_sock(s);
    assert(port != 0U);
    return port;
}

template <typename Predicate>
void wait_until(
    Predicate&& predicate,
    const std::string_view what = "condition",
    const std::chrono::milliseconds timeout = 15'000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(
                "timeout waiting for " + std::string{what});
        }
        std::this_thread::sleep_for(2ms);
    }
}

[[nodiscard]] std::string current_utc_sending_time() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t secs = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch()) %
                    1000;
    std::tm utc{};
#ifdef _WIN32
    (void)::gmtime_s(&utc, &secs);
#else
    (void)::gmtime_r(&secs, &utc);
#endif
    std::array<char, 32U> buf{};
    const int n = std::snprintf(
        buf.data(),
        buf.size(),
        "%04d%02d%02d-%02d:%02d:%02d.%03d",
        utc.tm_year + 1900,
        utc.tm_mon + 1,
        utc.tm_mday,
        utc.tm_hour,
        utc.tm_min,
        utc.tm_sec,
        static_cast<int>(ms.count()));
    return n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n))
                 : std::string{"20260101-00:00:00.000"};
}

void put_be(
    std::vector<std::byte>& bytes,
    const std::size_t offset,
    const std::size_t width,
    std::uint64_t value) {
    for (std::size_t i = offset + width; i-- > offset;) {
        bytes[i] = static_cast<std::byte>(value & 0xffU);
        value >>= 8U;
    }
}

void put_ascii(
    std::vector<std::byte>& bytes,
    const std::size_t offset,
    const std::size_t width,
    const std::string_view text,
    const bool left_pad = false) {
    std::fill_n(
        bytes.begin() + static_cast<std::ptrdiff_t>(offset),
        width,
        std::byte{' '});
    const std::size_t dst = left_pad ? offset + width - text.size() : offset;
    for (std::size_t i = 0U; i < text.size(); ++i) {
        bytes[dst + i] =
            static_cast<std::byte>(static_cast<unsigned char>(text[i]));
    }
}

[[nodiscard]] std::vector<std::byte> itch_msg(
    const char type,
    const std::size_t size,
    const std::uint16_t locate,
    const std::uint64_t ts) {
    std::vector<std::byte> out(size);
    out[0] = static_cast<std::byte>(static_cast<unsigned char>(type));
    if (size >= 11U) {
        put_be(out, 1U, 2U, locate);
        put_be(out, 5U, 6U, ts);
    }
    return out;
}

[[nodiscard]] std::vector<std::byte> soup_frame(
    const char type,
    const std::vector<std::byte>& payload = {}) {
    std::vector<std::byte> out(3U + payload.size());
    put_be(out, 0U, 2U, payload.size() + 1U);
    out[2] = static_cast<std::byte>(static_cast<unsigned char>(type));
    if (!payload.empty()) {
        std::memcpy(out.data() + 3U, payload.data(), payload.size());
    }
    return out;
}

[[nodiscard]] std::vector<std::byte> mold_heartbeat(const std::uint64_t next_seq) {
    std::vector<std::byte> out(20U);
    put_ascii(out, 0U, 10U, "MX00000001");
    put_be(out, 10U, 8U, next_seq);
    put_be(out, 18U, 2U, 0U);
    return out;
}

[[nodiscard]] std::vector<std::byte> build_glimpse_spin() {
    std::vector<std::byte> stream;
    const auto append_vec = [&](const std::vector<std::byte>& chunk) {
        stream.insert(stream.end(), chunk.begin(), chunk.end());
    };
    std::vector<std::byte> accepted(30U, std::byte{' '});
    put_ascii(accepted, 0U, 10U, "GS00000001");
    put_ascii(accepted, 10U, 20U, "1", true);
    append_vec(soup_frame('A', accepted));

    auto dir = itch_msg('R', 39U, 1U, 1U);
    put_ascii(dir, 11U, 8U, "ALPHA");
    append_vec(soup_frame('S', dir));

    auto act = itch_msg('H', 25U, 1U, 2U);
    put_ascii(act, 11U, 8U, "ALPHA");
    act[19] = std::byte{'T'};
    append_vec(soup_frame('S', act));

    auto bid = itch_msg('A', 36U, 1U, 3U);
    put_be(bid, 11U, 8U, 100U);
    bid[19] = std::byte{'B'};
    put_be(bid, 20U, 4U, 10U);
    put_ascii(bid, 24U, 8U, "ALPHA");
    put_be(bid, 32U, 4U, 95U);
    append_vec(soup_frame('S', bid));

    auto ask = itch_msg('A', 36U, 1U, 4U);
    put_be(ask, 11U, 8U, 101U);
    ask[19] = std::byte{'S'};
    put_be(ask, 20U, 4U, 10U);
    put_ascii(ask, 24U, 8U, "ALPHA");
    put_be(ask, 32U, 4U, 100U);
    append_vec(soup_frame('S', ask));

    std::vector<std::byte> end_g(21U, std::byte{' '});
    end_g[0] = std::byte{'G'};
    put_ascii(end_g, 1U, 20U, "1", true);
    append_vec(soup_frame('S', end_g));
    append_vec(soup_frame('Z'));
    return stream;
}

class LoopbackMockXFeedServer final {
public:
    LoopbackMockXFeedServer(
        const std::uint16_t udp_target_port,
        const std::uint16_t glimpse_listen_port)
        : udp_target_port_(udp_target_port) {
        listen_sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        assert(listen_sock_ != kInvalidSocket);
        const int reuse = 1;
        (void)::setsockopt(
            listen_sock_,
            SOL_SOCKET,
            SO_REUSEADDR,
            reinterpret_cast<const char*>(&reuse),
            sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(glimpse_listen_port);
        assert(::bind(
                   listen_sock_,
                   reinterpret_cast<const sockaddr*>(&addr),
                   static_cast<int>(sizeof(addr))) == 0);
        assert(::listen(listen_sock_, 4) == 0);

        udp_thread_ = std::thread([this] { udp_loop(); });
        tcp_thread_ = std::thread([this] { tcp_loop(); });
    }

    ~LoopbackMockXFeedServer() { stop(); }

    void stop() noexcept {
        if (stopped_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const NativeSocket ls = listen_sock_;
        listen_sock_ = kInvalidSocket;
        shutdown_sock(ls);
        close_sock(ls);
        if (udp_thread_.joinable()) {
            udp_thread_.join();
        }
        if (tcp_thread_.joinable()) {
            tcp_thread_.join();
        }
    }

private:
    void udp_loop() noexcept {
        const NativeSocket u = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (u == kInvalidSocket) {
            return;
        }
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dst.sin_port = htons(udp_target_port_);
        const auto hb = mold_heartbeat(1U);
        while (!stopped_.load(std::memory_order_acquire)) {
            (void)::sendto(
                u,
                reinterpret_cast<const char*>(hb.data()),
                static_cast<int>(hb.size()),
                0,
                reinterpret_cast<const sockaddr*>(&dst),
                static_cast<int>(sizeof(dst)));
            std::this_thread::sleep_for(10ms);
        }
        close_sock(u);
    }

    void tcp_loop() noexcept {
        const auto spin = build_glimpse_spin();
        while (!stopped_.load(std::memory_order_acquire)) {
            const NativeSocket ls = listen_sock_;
            if (ls == kInvalidSocket) {
                break;
            }
            fd_set rfds{};
            FD_ZERO(&rfds);
            FD_SET(ls, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 20'000;
            const int ready = ::select(
#ifdef _WIN32
                0,
#else
                ls + 1,
#endif
                &rfds,
                nullptr,
                nullptr,
                &tv);
            if (ready <= 0) {
                continue;
            }
            const NativeSocket client = ::accept(ls, nullptr, nullptr);
            if (client == kInvalidSocket) {
                break;
            }
#ifdef _WIN32
            const DWORD rcv_to = 500U;
            (void)::setsockopt(
                client,
                SOL_SOCKET,
                SO_RCVTIMEO,
                reinterpret_cast<const char*>(&rcv_to),
                sizeof(rcv_to));
#else
            timeval rcv_to{};
            rcv_to.tv_sec = 0;
            rcv_to.tv_usec = 500'000;
            (void)::setsockopt(
                client,
                SOL_SOCKET,
                SO_RCVTIMEO,
                reinterpret_cast<const char*>(&rcv_to),
                sizeof(rcv_to));
#endif
            std::array<char, 54U> login{};
            std::size_t read_bytes = 0U;
            while (read_bytes < login.size()) {
                const int got = ::recv(
                    client,
                    login.data() + read_bytes,
                    static_cast<int>(login.size() - read_bytes),
                    0);
                if (got <= 0) {
                    break;
                }
                read_bytes += static_cast<std::size_t>(got);
            }
            if (read_bytes == login.size()) {
                std::size_t off = 0U;
                while (off < spin.size()) {
                    const int sent = ::send(
                        client,
                        reinterpret_cast<const char*>(spin.data() + off),
                        static_cast<int>(spin.size() - off),
                        0);
                    if (sent <= 0) {
                        break;
                    }
                    off += static_cast<std::size_t>(sent);
                }
            }
            shutdown_sock(client);
            close_sock(client);
        }
    }

    std::uint16_t udp_target_port_{};
    NativeSocket listen_sock_{kInvalidSocket};
    std::atomic<bool> stopped_{false};
    std::thread udp_thread_;
    std::thread tcp_thread_;
};

// Pure-socket loopback FIX 4.4 wire acceptor that speaks real wire FIX 4.4 to
// sorxd's QuickFixSessionAdapter without crossing quickfix.dll C++ ABI types in
// the test driver.
class LoopbackFix44WireAcceptor final {
public:
    explicit LoopbackFix44WireAcceptor(const std::uint16_t port) {
        listen_sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        assert(listen_sock_ != kInvalidSocket);
        const int reuse = 1;
        (void)::setsockopt(
            listen_sock_,
            SOL_SOCKET,
            SO_REUSEADDR,
            reinterpret_cast<const char*>(&reuse),
            sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        assert(::bind(
                   listen_sock_,
                   reinterpret_cast<const sockaddr*>(&addr),
                   static_cast<int>(sizeof(addr))) == 0);
        assert(::listen(listen_sock_, 4) == 0);
        worker_ = std::thread([this] { accept_loop(); });
    }

    ~LoopbackFix44WireAcceptor() { stop(); }

    void stop() noexcept {
        if (stopped_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        force_disconnect();
        const NativeSocket ls = listen_sock_;
        listen_sock_ = kInvalidSocket;
        shutdown_sock(ls);
        close_sock(ls);
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void force_disconnect() noexcept {
        std::lock_guard lock(sock_mutex_);
        if (active_client_ != kInvalidSocket) {
            shutdown_sock(active_client_);
            close_sock(active_client_);
            active_client_ = kInvalidSocket;
        }
    }

    [[nodiscard]] std::size_t logon_count() const noexcept {
        return logons_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t last_logon_seq() const noexcept {
        return last_logon_seq_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t new_order_count() const noexcept {
        return news_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t cancel_count() const noexcept {
        return cancels_.load(std::memory_order_acquire);
    }

private:
    [[nodiscard]] static std::map<int, std::string> parse_fix(
        const std::string_view raw) {
        std::map<int, std::string> fields;
        std::size_t pos = 0U;
        while (pos < raw.size()) {
            const auto soh = raw.find('\x01', pos);
            if (soh == std::string_view::npos) {
                break;
            }
            const auto piece = raw.substr(pos, soh - pos);
            const auto eq = piece.find('=');
            if (eq != std::string_view::npos && eq > 0U) {
                try {
                    const int tag = std::stoi(std::string{piece.substr(0U, eq)});
                    fields[tag] = std::string{piece.substr(eq + 1U)};
                } catch (...) {
                }
            }
            pos = soh + 1U;
        }
        return fields;
    }

    [[nodiscard]] std::string encode_fix(
        const std::string_view msg_type,
        const std::vector<std::pair<int, std::string>>& body_fields) {
        const std::uint64_t seq = ++out_seq_;
        std::string body;
        body.reserve(256U);
        const auto add = [&](const int tag, const std::string_view val) {
            body += std::to_string(tag);
            body.push_back('=');
            body.append(val.data(), val.size());
            body.push_back('\x01');
        };
        add(35, msg_type);
        add(49, "VENUE-A");
        add(56, "SORX-A");
        add(34, std::to_string(seq));
        add(52, current_utc_sending_time());
        for (const auto& [t, v] : body_fields) {
            add(t, v);
        }
        std::string frame =
            std::string{"8=FIX.4.4"} + '\x01' + "9=" +
            std::to_string(body.size()) + '\x01' + body;
        std::uint32_t sum = 0U;
        for (const char ch : frame) {
            sum += static_cast<unsigned char>(ch);
        }
        std::array<char, 8U> csum{};
        (void)std::snprintf(
            csum.data(), csum.size(), "%03u", static_cast<unsigned>(sum % 256U));
        frame += "10=";
        frame += csum.data();
        frame.push_back('\x01');
        return frame;
    }

    [[nodiscard]] bool send_raw(
        const NativeSocket client,
        const std::string& data) noexcept {
        std::size_t off = 0U;
        while (off < data.size()) {
            const int sent = ::send(
                client,
                data.data() + off,
                static_cast<int>(data.size() - off),
                0);
            if (sent <= 0) {
                return false;
            }
            off += static_cast<std::size_t>(sent);
        }
        return true;
    }

    void handle_client(const NativeSocket client) noexcept {
        std::string rx;
        std::array<char, 4096U> chunk{};
        while (!stopped_.load(std::memory_order_acquire)) {
            fd_set rfds{};
            FD_ZERO(&rfds);
            FD_SET(client, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 20'000;
            const int ready = ::select(
#ifdef _WIN32
                0,
#else
                client + 1,
#endif
                &rfds,
                nullptr,
                nullptr,
                &tv);
            if (ready < 0) {
                break;
            }
            if (ready == 0) {
                continue;
            }
            const int got = ::recv(
                client, chunk.data(), static_cast<int>(chunk.size()), 0);
            if (got <= 0) {
                break;
            }
            rx.append(chunk.data(), static_cast<std::size_t>(got));

            while (true) {
                const std::string csum_tag = std::string{'\x01'} + "10=";
                const auto cpos = rx.find(csum_tag);
                if (cpos == std::string::npos || cpos + 8U > rx.size()) {
                    break;
                }
                const auto end_soh = rx.find('\x01', cpos + 4U);
                if (end_soh == std::string::npos) {
                    break;
                }
                const std::string msg = rx.substr(0U, end_soh + 1U);
                rx.erase(0U, end_soh + 1U);

                const auto f = parse_fix(msg);
                const auto it_type = f.find(35);
                if (it_type == f.end()) {
                    continue;
                }
                const std::string& mtype = it_type->second;
                if (mtype == "A") {
                    if (const auto s = f.find(34); s != f.end()) {
                        try {
                            last_logon_seq_.store(
                                std::stoull(s->second),
                                std::memory_order_release);
                        } catch (...) {
                        }
                    }
                    const std::string hb =
                        f.contains(108) ? f.at(108) : std::string{"5"};
                    if (!send_raw(
                            client,
                            encode_fix("A", {{98, "0"}, {108, hb}}))) {
                        return;
                    }
                    logons_.fetch_add(1U, std::memory_order_release);
                } else if (mtype == "1") {
                    const std::string req_id =
                        f.contains(112) ? f.at(112) : std::string{"TEST"};
                    if (!send_raw(client, encode_fix("0", {{112, req_id}}))) {
                        return;
                    }
                } else if (mtype == "2") {
                    // SequenceReset-GapFill up to current out_seq_ + 1.
                    const std::string begin_seq =
                        f.contains(7) ? f.at(7) : std::string{"1"};
                    const std::uint64_t gap_target = out_seq_ + 1U;
                    // Send GapFill at sequence = begin_seq without advancing
                    // out_seq_ below gap_target.
                    std::string body;
                    const auto add_gf = [&](const int tag,
                                            const std::string_view val) {
                        body += std::to_string(tag);
                        body.push_back('=');
                        body.append(val.data(), val.size());
                        body.push_back('\x01');
                    };
                    const std::string ts = current_utc_sending_time();
                    add_gf(35, "4");
                    add_gf(49, "VENUE-A");
                    add_gf(56, "SORX-A");
                    add_gf(34, begin_seq);
                    add_gf(43, "Y");
                    add_gf(52, ts);
                    add_gf(122, ts);
                    add_gf(123, "Y");
                    add_gf(36, std::to_string(gap_target));
                    std::string gf =
                        std::string{"8=FIX.4.4"} + '\x01' + "9=" +
                        std::to_string(body.size()) + '\x01' + body;
                    std::uint32_t sum = 0U;
                    for (const char ch : gf) {
                        sum += static_cast<unsigned char>(ch);
                    }
                    std::array<char, 8U> csum{};
                    (void)std::snprintf(
                        csum.data(),
                        csum.size(),
                        "%03u",
                        static_cast<unsigned>(sum % 256U));
                    gf += "10=";
                    gf += csum.data();
                    gf.push_back('\x01');
                    if (!send_raw(client, gf)) {
                        return;
                    }
                } else if (mtype == "5") {
                    (void)send_raw(client, encode_fix("5", {}));
                    return;
                } else if (mtype == "D") {
                    news_.fetch_add(1U, std::memory_order_release);
                    const std::string clordid = f.at(11);
                    const std::string symbol =
                        f.contains(55) ? f.at(55) : std::string{"ALPHA"};
                    const std::string side =
                        f.contains(54) ? f.at(54) : std::string{"1"};
                    const std::string qty = f.at(38);
                    const std::string price = f.at(44);
                    const std::string tif =
                        f.contains(59) ? f.at(59) : std::string{"3"};
                    const std::string ex_id =
                        "EX-" + std::to_string(++exec_seq_);
                    std::vector<std::pair<int, std::string>> rep{
                        {37, "ORD-" + clordid},
                        {11, clordid},
                        {17, ex_id},
                        {55, symbol},
                        {54, side},
                    };
                    if (tif == "3") {
                        rep.push_back({150, "F"});
                        rep.push_back({39, "2"});
                        rep.push_back({14, qty});
                        rep.push_back({151, "0"});
                        rep.push_back({32, qty});
                        rep.push_back({31, price});
                        rep.push_back({6, price});
                    } else {
                        rep.push_back({150, "0"});
                        rep.push_back({39, "0"});
                        rep.push_back({14, "0"});
                        rep.push_back({151, qty});
                        rep.push_back({6, "0"});
                    }
                    if (!send_raw(client, encode_fix("8", rep))) {
                        return;
                    }
                } else if (mtype == "F") {
                    cancels_.fetch_add(1U, std::memory_order_release);
                    const std::string cxl_id = f.at(11);
                    const std::string orig_id = f.at(41);
                    const std::string symbol =
                        f.contains(55) ? f.at(55) : std::string{"ALPHA"};
                    const std::string side =
                        f.contains(54) ? f.at(54) : std::string{"1"};
                    const std::string ex_id =
                        "EX-" + std::to_string(++exec_seq_);
                    std::vector<std::pair<int, std::string>> rep{
                        {37, "ORD-" + orig_id},
                        {11, cxl_id},
                        {41, orig_id},
                        {17, ex_id},
                        {150, "4"},
                        {39, "4"},
                        {55, symbol},
                        {54, side},
                        {14, "0"},
                        {151, "0"},
                        {6, "0"},
                    };
                    if (!send_raw(client, encode_fix("8", rep))) {
                        return;
                    }
                }
            }
        }
    }

    void accept_loop() noexcept {
        while (!stopped_.load(std::memory_order_acquire)) {
            const NativeSocket ls = listen_sock_;
            if (ls == kInvalidSocket) {
                break;
            }
            fd_set rfds{};
            FD_ZERO(&rfds);
            FD_SET(ls, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 20'000;
            const int ready = ::select(
#ifdef _WIN32
                0,
#else
                ls + 1,
#endif
                &rfds,
                nullptr,
                nullptr,
                &tv);
            if (ready <= 0) {
                continue;
            }
            const NativeSocket client = ::accept(ls, nullptr, nullptr);
            if (client == kInvalidSocket) {
                break;
            }
            {
                std::lock_guard lock(sock_mutex_);
                active_client_ = client;
            }
            handle_client(client);
            {
                std::lock_guard lock(sock_mutex_);
                if (active_client_ == client) {
                    shutdown_sock(active_client_);
                    close_sock(active_client_);
                    active_client_ = kInvalidSocket;
                }
            }
        }
    }

    NativeSocket listen_sock_{kInvalidSocket};
    std::mutex sock_mutex_;
    NativeSocket active_client_{kInvalidSocket};
    std::atomic<bool> stopped_{false};
    std::thread worker_;
    std::atomic<std::size_t> logons_{0U};
    std::atomic<std::uint64_t> last_logon_seq_{0U};
    std::atomic<std::size_t> news_{0U};
    std::atomic<std::size_t> cancels_{0U};
    std::uint64_t out_seq_{0U};
    std::uint64_t exec_seq_{0U};
};

struct DaemonProcess final {
#ifdef _WIN32
    HANDLE job{nullptr};
    PROCESS_INFORMATION pi{};
    bool active{};
#else
    pid_t pid{-1};
    bool active{};
#endif

    void start(const fs::path& yaml, const fs::path& ready) {
        const std::vector<std::string> args{
            SORX_DAEMON_EXECUTABLE,
            "--config",
            yaml.string(),
            "--ready-file",
            ready.string(),
        };
#ifdef _WIN32
        job = ::CreateJobObjectA(nullptr, nullptr);
        if (job != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags =
                JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            (void)::SetInformationJobObject(
                job,
                JobObjectExtendedLimitInformation,
                &info,
                sizeof(info));
        }
        std::string cmd;
        for (std::size_t i = 0U; i < args.size(); ++i) {
            if (i > 0U) {
                cmd.push_back(' ');
            }
            cmd.push_back('"');
            cmd += args[i];
            cmd.push_back('"');
        }
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        std::vector<char> buf(cmd.begin(), cmd.end());
        buf.push_back('\0');
        const BOOL ok = ::CreateProcessA(
            nullptr,
            buf.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NEW_PROCESS_GROUP,
            nullptr,
            nullptr,
            &si,
            &pi);
        assert(ok != 0);
        if (job != nullptr) {
            (void)::AssignProcessToJobObject(job, pi.hProcess);
        }
        active = true;
#else
        pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            std::vector<char*> argv;
            for (const auto& a : args) {
                argv.push_back(const_cast<char*>(a.c_str()));
            }
            argv.push_back(nullptr);
            ::execv(args[0].c_str(), argv.data());
            std::_Exit(127);
        }
        active = true;
#endif
    }

    [[nodiscard]] int wait_exit() {
        assert(active);
        active = false;
#ifdef _WIN32
        const DWORD waited = ::WaitForSingleObject(pi.hProcess, 15'000);
        assert(waited == WAIT_OBJECT_0);
        DWORD code = 999U;
        assert(::GetExitCodeProcess(pi.hProcess, &code) != 0);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        if (job != nullptr) {
            ::CloseHandle(job);
            job = nullptr;
        }
        return static_cast<int>(code);
#else
        int status = 0;
        assert(::waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status));
        return WEXITSTATUS(status);
#endif
    }

    ~DaemonProcess() {
        if (active) {
#ifdef _WIN32
            (void)::TerminateProcess(pi.hProcess, 99U);
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
            if (job != nullptr) {
                ::CloseHandle(job);
                job = nullptr;
            }
#else
            (void)::kill(pid, SIGKILL);
            int status = 0;
            (void)::waitpid(pid, &status, 0);
#endif
        }
    }
};

[[nodiscard]] std::string json_field(
    const std::string& json,
    const std::string_view key) {
    const std::string needle = "\"" + std::string{key} + "\": \"";
    const auto pos = json.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const auto start = pos + needle.size();
    const auto end = json.find('"', start);
    return end == std::string::npos ? std::string{}
                                    : json.substr(start, end - start);
}

}  // namespace

int main() {
    try {
        WinsockScope winsock;
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const fs::path root =
            fs::temp_directory_path() /
            ("sorx-daemon-qf-" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root);

        const std::uint16_t udp_port = pick_free_udp_port();
        const std::uint16_t glimpse_port = pick_free_tcp_port();
        const std::uint16_t fix_port = pick_free_tcp_port();

        LoopbackMockXFeedServer feed(udp_port, glimpse_port);
        LoopbackFix44WireAcceptor fix_acceptor(fix_port);

        const fs::path yaml_path = root / "sorxd-qf.yaml";
        const fs::path ready_path = root / "ready.json";
        {
            std::ofstream out(yaml_path, std::ios::binary | std::ios::trunc);
            assert(out);
            out << "sorx_version: 1\n"
                << "account_id: ACCOUNT-QF-DAEMON\n"
                << "maximum_aggressive_venues: 1\n"
                << "ingress_capacity: 256\n"
                << "risk_generation: 1\n\n"
                << "persistence:\n"
                << "  journal_path: "
                << (root / "state" / "orders.journal").generic_string() << "\n"
                << "  checkpoint_path: "
                << (root / "state" / "orders.checkpoint").generic_string()
                << "\n"
                << "  commit_log_slots: 2048\n"
                << "  cancel_reserved_slots: 64\n"
                << "  reconciliation_reserved_slots: 32\n\n"
                << "daemon:\n"
                << "  ingress_listen: 127.0.0.1:0\n"
                << "  management_listen: 127.0.0.1:0\n"
                << "  state_directory: " << (root / "state").generic_string()
                << "\n\n"
                << "instruments:\n"
                << "  - id: 1\n"
                << "    symbol: ALPHA\n"
                << "    algorithm: price_priority\n"
                << "    allowed: true\n"
                << "    maximum_parent_quantity: 1000\n"
                << "    maximum_child_quantity: 1000\n"
                << "    maximum_parent_notional: 10000000\n"
                << "    maximum_child_notional: 10000000\n"
                << "    minimum_price: 1\n"
                << "    maximum_price: 10000\n"
                << "    maximum_open_parents: 32\n"
                << "    maximum_open_children: 64\n"
                << "    maximum_gross_outstanding: 10000\n\n"
                << "venues:\n"
                << "  - id: 1\n"
                << "    name: VENUE-A\n"
                << "    admin_state: UP\n"
                << "    risk_allowed: true\n"
                << "    maximum_outstanding: 5000\n"
                << "    market_data_ingress_capacity: 256\n"
                << "    order_entry_ingress_capacity: 256\n"
                << "    cancel_egress_capacity: 16\n"
                << "    normal_egress_capacity: 32\n"
                << "    market_data_channel_id: 101\n"
                << "    market_data_profile_id: 201\n"
                << "    order_entry_profile_id: 301\n"
                << "    market_data_profile: MockXItchV1\n"
                << "    market_data_session: MD-A\n"
                << "    order_entry_profile: MockXFix44V1\n"
                << "    order_entry_session: FIX-A\n"
                << "    dictionary_identity: FIX44-MOCKX-2026\n"
                << "    sender_comp_id: SORX-A\n"
                << "    target_comp_id: VENUE-A\n"
                << "    market_data_endpoint: 127.0.0.1:" << udp_port << "\n"
                << "    glimpse_endpoint: 127.0.0.1:" << glimpse_port << "\n"
                << "    glimpse_password: SECRET_A\n"
                << "    order_entry_endpoint: 127.0.0.1:" << fix_port << "\n\n"
                << "routes:\n"
                << "  - instrument_id: 1\n"
                << "    venue_id: 1\n"
                << "    wire_symbol: ALPHA\n"
                << "    price_numerator: 1\n"
                << "    price_denominator: 1\n"
                << "    quantity_numerator: 1\n"
                << "    quantity_denominator: 1\n"
                << "    aggressive_ioc: true\n"
                << "    passive_gtc: true\n"
                << "    allocation_cap: 1000\n"
                << "    aggressive_priority: 1\n"
                << "    passive_priority: 1\n"
                << "    configured_latency_ns: 100\n";
        }

        // Run 1: boot sorxd, wait for Ready, execute SOBP -> QuickFIX 4.4 round
        // trip, exercise FIX disconnect/reconnect, rest + cancel passive order,
        // and shut down cleanly.
        std::uint64_t run1_last_logon_seq = 0U;
        {
            DaemonProcess d1;
            d1.start(yaml_path, ready_path);

            std::string mgmt_ep;
            std::string ingress_ep;
            wait_until(
                [&] {
                    if (!fs::exists(ready_path)) {
                        return false;
                    }
                    std::ifstream in(ready_path, std::ios::binary);
                    const std::string text{
                        std::istreambuf_iterator<char>{in},
                        std::istreambuf_iterator<char>{}};
                    mgmt_ep = json_field(text, "management_endpoint");
                    ingress_ep = json_field(text, "ingress_endpoint");
                    return !mgmt_ep.empty() && !ingress_ep.empty();
                },
                "run 1 ready.json");

            ManagementClient mgmt(mgmt_ep);
            wait_until(
                [&] {
                    return mgmt.get_status().appliance_status ==
                           wire::ApplianceStatus::Ready;
                },
                "run 1 Ready status");
            assert(fix_acceptor.logon_count() >= 1U);

            SobpClient client(ingress_ep, 101U);
            client.connect_and_logon("ACCOUNT-QF-DAEMON");

            wire::NewOrderPayload ioc{};
            ioc.parent_order_id = 1U;
            ioc.instrument_id = 1U;
            ioc.side = wire::Side::Buy;
            ioc.intent = wire::RoutingIntent::AggressiveIoc;
            ioc.quantity = 4U;
            ioc.limit_price = 100;
            assert(wire::assign_text(ioc.client_order_id, "QF-IOC-1"));
            const auto ack = client.send_new_order(1U, ioc);
            assert(ack.header.message_type == wire::MessageType::DurableAck);

            bool filled = false;
            wait_until(
                [&] {
                    if (const auto msg = client.poll_message(20ms)) {
                        if (msg->header.message_type ==
                            wire::MessageType::Execution) {
                            const auto& ep =
                                std::get<wire::ExecutionPayload>(msg->payload);
                            if (ep.parent_order_id == 1U &&
                                ep.status == wire::ExecutionStatus::Filled &&
                                ep.cumulative_quantity == 4U) {
                                filled = true;
                            }
                        }
                    }
                    return filled;
                },
                "IOC order Filled report");

            wire::NewOrderPayload passive{};
            passive.parent_order_id = 2U;
            passive.instrument_id = 1U;
            passive.side = wire::Side::Buy;
            passive.intent = wire::RoutingIntent::PassiveGtc;
            passive.quantity = 3U;
            passive.limit_price = 90;
            assert(wire::assign_text(passive.client_order_id, "QF-GTC-2"));
            assert(client.send_new_order(2U, passive).header.message_type ==
                   wire::MessageType::DurableAck);
            wait_until(
                [&] { return fix_acceptor.new_order_count() == 2U; },
                "passive GTC NewOrderSingle on FIX wire");

            const std::size_t logons_before = fix_acceptor.logon_count();
            fix_acceptor.force_disconnect();
            wait_until(
                [&] {
                    return fix_acceptor.logon_count() > logons_before &&
                           mgmt.get_status().appliance_status ==
                               wire::ApplianceStatus::Ready;
                },
                "QuickFIX reconnect and Ready restoration");
            run1_last_logon_seq = fix_acceptor.last_logon_seq();
            assert(run1_last_logon_seq > 1U);

            wire::CancelOrderPayload cxl{};
            cxl.parent_order_id = 2U;
            assert(wire::assign_text(cxl.client_order_id, "QF-CXL-2"));
            assert(client.send_cancel_order(3U, cxl).header.message_type ==
                   wire::MessageType::DurableAck);
            wait_until(
                [&] { return fix_acceptor.cancel_count() == 1U; },
                "OrderCancelRequest on FIX wire");

            wait_until(
                [&] {
                    const auto st = mgmt.get_status();
                    return st.active_parents == 0U && st.active_children == 0U;
                },
                "passive order terminal accounting");

            client.close();
            mgmt.request_shutdown();
            assert(d1.wait_exit() == 0);
        }

        // Run 2: restart sorxd on the same state_directory -> verify clean
        // journal, checkpoint, and QuickFIX FileStore sequence recovery!
        {
            const std::size_t logons_before = fix_acceptor.logon_count();
            DaemonProcess d2;
            d2.start(yaml_path, ready_path);

            std::string mgmt_ep;
            wait_until(
                [&] {
                    if (!fs::exists(ready_path)) {
                        return false;
                    }
                    std::ifstream in(ready_path, std::ios::binary);
                    const std::string text{
                        std::istreambuf_iterator<char>{in},
                        std::istreambuf_iterator<char>{}};
                    mgmt_ep = json_field(text, "management_endpoint");
                    return !mgmt_ep.empty();
                },
                "run 2 ready.json");

            ManagementClient mgmt(mgmt_ep);
            wait_until(
                [&] {
                    const auto st = mgmt.get_status();
                    return fix_acceptor.logon_count() > logons_before &&
                           st.appliance_status == wire::ApplianceStatus::Ready &&
                           !st.recovery_pending && st.last_ingress_sequence > 1U;
                },
                "run 2 Ready after journal + FileStore recovery");
            // Prove QuickFIX FileStore preserved SenderMsgSeqNum across process
            // restart!
            assert(fix_acceptor.last_logon_seq() > run1_last_logon_seq);

            mgmt.request_shutdown();
            assert(d2.wait_exit() == 0);
        }

        fix_acceptor.stop();
        feed.stop();
        fs::remove_all(root, ec);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "sorx_daemon_quickfix_tests failed: " << ex.what() << '\n';
        return 1;
    }
}
