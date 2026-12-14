#include "sorx/appliance/daemon.hpp"

#include "sorx/persistence/journal.hpp"
#include "sorx/runtime_queues.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace sorx::appliance {
namespace {

namespace wire = protocol::sobp_v1;

[[nodiscard]] std::uint64_t steady_now_ns() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return ns > 0 ? static_cast<std::uint64_t>(ns) : 1U;
}

[[nodiscard]] std::optional<std::string> read_env_var(
    const std::string& name) {
#ifdef _WIN32
    char* buffer = nullptr;
    std::size_t length = 0U;
    if (_dupenv_s(&buffer, &length, name.c_str()) != 0 || buffer == nullptr) {
        return std::nullopt;
    }
    std::string value{buffer};
    std::free(buffer);
    return value;
#else
    const char* value = std::getenv(name.c_str());
    if (value == nullptr) {
        return std::nullopt;
    }
    return std::string{value};
#endif
}

struct HostPort final {
    std::string host;
    std::uint16_t port{};
};

[[nodiscard]] HostPort split_host_port(
    const std::string_view text,
    const std::string_view label) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos || colon == 0U ||
        colon + 1U >= text.size()) {
        throw DaemonStartupError(
            78,
            "invalid " + std::string{label} + ": " + std::string{text});
    }
    std::uint32_t port = 0U;
    const auto port_part = text.substr(colon + 1U);
    const auto parsed = std::from_chars(
        port_part.data(), port_part.data() + port_part.size(), port);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != port_part.data() + port_part.size() || port == 0U ||
        port > 65'535U) {
        throw DaemonStartupError(
            78,
            "invalid port in " + std::string{label} + ": " +
                std::string{text});
    }
    return HostPort{
        std::string{text.substr(0U, colon)},
        static_cast<std::uint16_t>(port),
    };
}

[[nodiscard]] bool is_ipv4_multicast(const std::string_view host) noexcept {
    const auto dot = host.find('.');
    if (dot == std::string_view::npos || dot == 0U) {
        return false;
    }
    std::uint32_t first = 0U;
    const auto parsed =
        std::from_chars(host.data(), host.data() + dot, first);
    return parsed.ec == std::errc{} && parsed.ptr == host.data() + dot &&
           first >= 224U && first <= 239U;
}

[[nodiscard]] bool terminal_child_state(const ChildState state) noexcept {
    return state == ChildState::Filled || state == ChildState::Canceled ||
           state == ChildState::Rejected;
}

[[nodiscard]] ReconciliationEvent conservative_child_reconciliation(
    const ChildSnapshot& child) noexcept {
    return ReconciliationEvent{
        child.id,
        child.state == ChildState::Prepared
            ? ReconciliationDisposition::DefinitelyUnsent
            : ReconciliationDisposition::Unresolved,
        child.filled,
    };
}

[[nodiscard]] std::string utc_fix_transact_time() {
    const auto now = std::chrono::system_clock::now();
    const auto secs = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    if (gmtime_s(&utc, &secs) != 0) {
        return "20260101-00:00:00.000";
    }
#else
    if (gmtime_r(&secs, &utc) == nullptr) {
        return "20260101-00:00:00.000";
    }
#endif
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch()) %
                    1000;
    std::array<char, 32U> buf{};
    const int n = std::snprintf(
        buf.data(),
        buf.size(),
        "%04d%02d%02d-%02d:%02d:%02d.%03lld",
        utc.tm_year + 1900,
        utc.tm_mon + 1,
        utc.tm_mday,
        utc.tm_hour,
        utc.tm_min,
        utc.tm_sec,
        static_cast<long long>(ms.count()));
    if (n <= 0 || static_cast<std::size_t>(n) >= buf.size()) {
        return "20260101-00:00:00.000";
    }
    return std::string{buf.data(), static_cast<std::size_t>(n)};
}

// QuickFIX-free venue session used for:
// 1. Deterministic CTest lifecycle tests with injected DaemonVenueTestSeams
//    (across both SORX_ENABLE_QUICKFIX=OFF and ON builds), and
// 2. RecoveryOnly market-data-only subprocess startup when no
//    order_entry_endpoint / quickfix_settings_path is configured.
class AdapterDaemonVenueSession final : public IDaemonVenueSession {
public:
    AdapterDaemonVenueSession(
        SorRuntime& runtime,
        ResolvedDaemonVenueConfig config,
        DaemonVenueTestSeams seams)
        : runtime_(runtime),
          config_(std::move(config)),
          egress_(runtime.prepare_egress(config_.venue.id)),
          fix_profile_(config_.fix_profile),
          seams_(std::move(seams)),
          md_sink_(std::make_shared<SinkBridge>(*this)),
          oe_queue_(1'024U) {
        for (const auto& inst : instruments_for_venue()) {
            books_.emplace(inst, std::nullopt);
            instrument_order_.push_back(inst);
        }
        if (config_.market_data.has_value() &&
            !seams_.disable_native_market_data) {
            md_session_ = std::make_unique<adapters::MockXMdSession>(
                *config_.market_data, md_sink_);
        }
    }

    ~AdapterDaemonVenueSession() override { stop(); }

    [[nodiscard]] VenueId venue_id() const noexcept override {
        return config_.venue.id;
    }

    [[nodiscard]] bool reconcile_recovered_children() override {
        if (!runtime_.recovery_pending()) {
            return false;
        }
        const SorSnapshot snap = runtime_.inspect();
        bool ok = true;
        for (const auto& child : snap.children) {
            if (child.venue != venue_id() ||
                terminal_child_state(child.state)) {
                continue;
            }
            ok = runtime_.publish(conservative_child_reconciliation(child)) &&
                 ok;
        }
        return ok;
    }

    [[nodiscard]] bool start() override {
        bool expected = false;
        if (!started_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            return false;
        }
        worker_running_.store(true, std::memory_order_release);
        worker_ = std::thread([this] { worker_loop(); });

        if (seams_.order_entry_transport.has_value() &&
            seams_.order_entry_transport->start) {
            std::string err;
            if (!seams_.order_entry_transport->start(err)) {
                fail_closed(
                    err.empty() ? "order-entry test transport start failed"
                                : err);
                stop();
                return false;
            }
        }
        if (md_session_) {
            try {
                md_session_->start();
            } catch (const std::exception& ex) {
                fail_closed(
                    std::string{"market-data session failed to start: "} +
                    ex.what());
                stop();
                return false;
            }
        }
        return true;
    }

    void begin_shutdown_cancel_drain() noexcept override {
        cancel_only_drain_.store(true, std::memory_order_release);
        wake_.notify_all();
    }

    [[nodiscard]] bool drain_pending_cancels(
        const std::chrono::milliseconds timeout) noexcept override {
        begin_shutdown_cancel_drain();
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true) {
            std::size_t pending = 0U;
            try {
                pending = runtime_.pending_cancel_egress_count(venue_id());
            } catch (...) {
                return false;
            }
            if (pending == 0U && oe_queue_.size() == 0U) {
                return true;
            }
            if (!worker_running_.load(std::memory_order_acquire) ||
                failed_.load(std::memory_order_acquire) ||
                current_oe_.load(std::memory_order_acquire) !=
                    OrderEntryState::Ready) {
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            wake_.notify_all();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    void stop() noexcept override {
        if (!started_.load(std::memory_order_acquire)) {
            return;
        }
        bool expected = false;
        if (!stopping_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            if (worker_.joinable()) {
                worker_.join();
            }
            return;
        }
        if (md_session_) {
            md_session_->stop();
        }
        if (seams_.order_entry_transport.has_value() &&
            seams_.order_entry_transport->stop) {
            try {
                seams_.order_entry_transport->stop();
            } catch (...) {
            }
        }
        stop_worker_.store(true, std::memory_order_release);
        wake_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] bool attempt_complete_recovery() override {
        if (failed_.load(std::memory_order_acquire) || !is_ready()) {
            return false;
        }
        try {
            if (!runtime_.recovery_pending()) {
                return true;
            }
            return runtime_.complete_recovery() && !runtime_.recovery_pending();
        } catch (...) {
            fail_closed("SorRuntime::complete_recovery threw");
            return false;
        }
    }

    [[nodiscard]] bool failed() const noexcept override {
        return failed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] VenueLiveReadinessSnapshot live_readiness() const override {
        std::lock_guard lock(state_mutex_);
        VenueLiveReadinessSnapshot snap;
        snap.venue = venue_id();
        snap.name = config_.venue.name;
        snap.feed_ready = feed_ready_locked();
        snap.order_entry_ready =
            current_oe_.load(std::memory_order_acquire) ==
            OrderEntryState::Ready;
        snap.failed_closed = failed_.load(std::memory_order_acquire);
        snap.adapter_market_data_state = current_md_;
        snap.adapter_order_entry_state =
            current_oe_.load(std::memory_order_acquire);
        snap.adjacency_generation = adjacency_generation_;
        snap.new_dispatches =
            new_dispatches_.load(std::memory_order_relaxed);
        snap.cancel_dispatches =
            cancel_dispatches_.load(std::memory_order_relaxed);
        snap.local_udp_port =
            md_session_ ? md_session_->local_udp_port() : 0U;
        snap.last_error_detail = error_detail_;
        return snap;
    }

    [[nodiscard]] bool try_publish_test_market_data(
        adapters::MockXMdPublication publication) noexcept override {
        if (md_session_ != nullptr) {
            return false;
        }
        return md_sink_->try_publish(std::move(publication));
    }

    [[nodiscard]] bool ingest_test_order_entry_state(
        const OrderEntryState state) override {
        if (!seams_.order_entry_transport.has_value()) {
            return false;
        }
        const bool pushed = oe_queue_.try_push(OrderEntryEvent{
            OrderEntrySessionEvent{venue_id(), config_.session_epoch, state}});
        if (pushed) {
            wake_.notify_one();
        }
        return pushed;
    }

    [[nodiscard]] bool ingest_test_fix_application(
        const std::string_view message_type,
        const std::uint64_t inbound_session_sequence,
        const std::span<const adapters::mockx::FixField> fields) override {
        if (!seams_.order_entry_transport.has_value()) {
            return false;
        }
        adapters::mockx::NormalizeResult norm;
        if (message_type == "8") {
            norm = fix_profile_.normalize_execution_report(
                venue_id(), config_.session_epoch, fields);
        } else if (message_type == "9") {
            norm = fix_profile_.normalize_cancel_reject(
                venue_id(),
                config_.session_epoch,
                inbound_session_sequence,
                fields);
        } else {
            fail_closed(
                "unsupported FIX application message: " +
                std::string{message_type});
            return false;
        }
        if (!norm.ok) {
            fail_closed("invalid FIX report: " + norm.error);
            return false;
        }
        const bool pushed = oe_queue_.try_push(
            OrderEntryEvent{ExecutionReportEvent{std::move(norm.report)}});
        if (pushed) {
            wake_.notify_one();
        }
        return pushed;
    }

private:
    using OrderEntryEvent = std::variant<
        OrderEntrySessionEvent,
        LocalDispatchEvent,
        ExecutionReportEvent>;

    struct SinkBridge final : adapters::MockXMdPublicationSink {
        explicit SinkBridge(AdapterDaemonVenueSession& owner_ref)
            : owner(owner_ref), queue(1'024U) {}

        [[nodiscard]] bool try_publish(
            adapters::MockXMdPublication publication) noexcept override {
            const bool ok = queue.try_publish(std::move(publication));
            if (!ok) {
                owner.fail_closed("market-data publication queue exhausted");
            }
            owner.wake_.notify_one();
            return ok;
        }

        AdapterDaemonVenueSession& owner;
        adapters::BoundedMockXMdPublicationSink queue;
    };

    [[nodiscard]] std::vector<InstrumentId> instruments_for_venue() const {
        if (config_.market_data.has_value() &&
            !config_.market_data->adapter.instruments.empty()) {
            std::vector<InstrumentId> out;
            for (const auto& b : config_.market_data->adapter.instruments) {
                out.push_back(b.instrument);
            }
            return out;
        }
        return {};
    }

    [[nodiscard]] bool feed_ready_locked() const noexcept {
        if (current_md_ != MarketDataState::Live || books_.empty()) {
            return false;
        }
        return std::all_of(
            books_.begin(), books_.end(), [](const auto& kv) {
                return kv.second.has_value() && kv.second->valid() &&
                       kv.second->feed_state == MarketDataState::Live;
            });
    }

    [[nodiscard]] bool is_ready() const noexcept {
        std::lock_guard lock(state_mutex_);
        return feed_ready_locked() &&
               current_oe_.load(std::memory_order_acquire) ==
                   OrderEntryState::Ready &&
               !failed_.load(std::memory_order_acquire);
    }

    void fail_closed(std::string detail) noexcept {
        {
            std::lock_guard lock(state_mutex_);
            error_detail_ = std::move(detail);
        }
        failed_.store(true, std::memory_order_release);
        wake_.notify_all();
    }

    void publish_adjacency_locked() noexcept {
        ++adjacency_generation_;
        const bool is_failed = failed_.load(std::memory_order_acquire);
        const bool md_ok = feed_ready_locked();
        const OrderEntryState oe_state =
            current_oe_.load(std::memory_order_acquire);
        for (const auto inst : instrument_order_) {
            CandidateRuntimeView view;
            view.venue = venue_id();
            view.adjacency_generation = adjacency_generation_;
            const auto found = books_.find(inst);
            if (current_md_ == MarketDataState::Live &&
                found != books_.end() && found->second.has_value()) {
                view.book = found->second;
            }
            view.market_data_state = current_md_;
            view.order_entry_state = oe_state;
            view.egress_state =
                oe_state == OrderEntryState::Ready && !is_failed
                    ? EgressState::Ready
                    : EgressState::Congested;
            view.instrument_state = view.book.has_value()
                                        ? view.book->trading_state
                                        : InstrumentState::Unknown;
            view.feed_sufficiently_fresh = md_ok && view.book.has_value();
            if (!seams_.disable_native_market_data) {
                view.maximum_quote_age_ns =
                    static_cast<std::uint64_t>(config_.maximum_quote_age.count());
            }
            view.conversion_compatible = true;
            view.risk_allowed = !is_failed;
            (void)runtime_.publish(RuntimeViewPublishedEvent{inst, view});
        }
    }

    void handle_md_publication(adapters::MockXMdPublication pub) noexcept {
        std::lock_guard lock(state_mutex_);
        std::visit(
            [this](auto&& payload) {
                using T = std::decay_t<decltype(payload)>;
                if constexpr (std::is_same_v<T, md::EngineUpdate>) {
                    current_md_ = payload.state;
                    if (payload.state != MarketDataState::Live) {
                        for (auto& [_, book] : books_) {
                            book.reset();
                        }
                    }
                    for (const auto& book : payload.publications) {
                        if (books_.contains(book.instrument)) {
                            books_[book.instrument] = book;
                        }
                    }
                    publish_adjacency_locked();
                } else {
                    if (payload.current ==
                            adapters::MockXMdSessionState::Failed ||
                        payload.error !=
                            adapters::MockXMdSessionError::None) {
                        current_md_ = MarketDataState::Failed;
                        for (auto& [_, book] : books_) {
                            book.reset();
                        }
                        error_detail_ = "MockX market-data session failed";
                        failed_.store(true, std::memory_order_release);
                    } else if (
                        payload.current ==
                        adapters::MockXMdSessionState::Live) {
                        current_md_ = MarketDataState::Live;
                    } else if (
                        payload.current ==
                        adapters::MockXMdSessionState::Recovering) {
                        current_md_ = MarketDataState::Recovering;
                        for (auto& [_, book] : books_) {
                            book.reset();
                        }
                    } else if (
                        payload.current ==
                        adapters::MockXMdSessionState::Stitching) {
                        current_md_ = MarketDataState::Stitching;
                    } else {
                        current_md_ = MarketDataState::Snapshotting;
                    }
                    publish_adjacency_locked();
                }
            },
            std::move(pub.payload));
    }

    void handle_oe_event(OrderEntryEvent ev) noexcept {
        std::visit(
            [this](auto&& item) {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, OrderEntrySessionEvent>) {
                    current_oe_.store(item.state, std::memory_order_release);
                    (void)runtime_.publish(item);
                    if (item.state == OrderEntryState::Degraded) {
                        fail_closed("order-entry session degraded");
                    }
                    std::lock_guard lock(state_mutex_);
                    publish_adjacency_locked();
                } else if constexpr (std::is_same_v<T, LocalDispatchEvent>) {
                    const auto st = item.result.state;
                    (void)runtime_.publish(std::move(item));
                    if (st != adapters::LocalDispatchState::AcceptedLocally) {
                        fail_closed("non-definitive local dispatch outcome");
                    }
                } else {
                    (void)runtime_.publish(std::move(item));
                }
            },
            std::move(ev));
    }

    [[nodiscard]] bool drain_one_egress() noexcept {
        if (!seams_.order_entry_transport.has_value() ||
            !seams_.order_entry_transport->send ||
            failed_.load(std::memory_order_acquire) ||
            current_oe_.load(std::memory_order_acquire) !=
                OrderEntryState::Ready) {
            return false;
        }
        if (seams_.permit_egress && !seams_.permit_egress()) {
            return false;
        }
        const CoreEffect* effect = nullptr;
        try {
            effect = cancel_only_drain_.load(std::memory_order_acquire)
                         ? runtime_.poll_cancel_egress_into(egress_)
                         : runtime_.poll_egress_into(egress_);
        } catch (...) {
            fail_closed("SorRuntime egress poll threw");
            return false;
        }
        if (effect == nullptr) {
            return false;
        }
        std::visit(
            [this](const auto& disp) {
                using T = std::decay_t<decltype(disp)>;
                constexpr bool is_cancel =
                    std::is_same_v<T, DispatchCancelEffect>;
                auto built = [&]() {
                    if constexpr (is_cancel) {
                        return fix_profile_.make_cancel(disp.intent);
                    } else {
                        return fix_profile_.make_new_order(disp.intent);
                    }
                }();
                adapters::LocalDispatchResult local;
                local.child = disp.intent.child;
                local.kind = is_cancel ? adapters::DispatchAttemptKind::Cancel
                                       : adapters::DispatchAttemptKind::New;
                local.attempt_id = disp.intent.dispatch_attempt_id;
                local.venue = disp.intent.venue;
                local.session_epoch = disp.intent.session_epoch;
                if constexpr (is_cancel) {
                    local.wire_order_id = disp.intent.cancel_wire_order_id;
                    cancel_dispatches_.fetch_add(1U, std::memory_order_relaxed);
                } else {
                    local.wire_order_id = disp.intent.wire_order_id;
                    new_dispatches_.fetch_add(1U, std::memory_order_relaxed);
                }
                if (!built.ok) {
                    local.state =
                        adapters::LocalDispatchState::DefinitelyUnsent;
                    local.detail = built.error;
                } else {
                    built.message.fields.push_back(adapters::mockx::FixField{
                        60, utc_fix_transact_time()});
                    try {
                        auto sent =
                            seams_.order_entry_transport->send(built.message);
                        local.state = sent.state;
                        local.detail = std::move(sent.detail);
                    } catch (const std::exception& ex) {
                        local.state = adapters::LocalDispatchState::Unknown;
                        local.detail = ex.what();
                    }
                }
                (void)runtime_.publish(LocalDispatchEvent{std::move(local)});
                if (local.state !=
                    adapters::LocalDispatchState::AcceptedLocally) {
                    fail_closed("non-definitive local dispatch result");
                }
            },
            *effect);
        return true;
    }

    void worker_loop() noexcept {
        while (true) {
            bool progressed = false;
            for (std::size_t i = 0U; i < 64U; ++i) {
                auto ev = oe_queue_.try_pop();
                if (!ev.has_value()) {
                    break;
                }
                handle_oe_event(std::move(*ev));
                progressed = true;
            }
            for (std::size_t i = 0U; i < 64U; ++i) {
                auto pub = md_sink_->queue.try_pop();
                if (!pub.has_value()) {
                    break;
                }
                handle_md_publication(std::move(*pub));
                progressed = true;
            }
            if (runtime_.recovery_pending() && is_ready()) {
                (void)attempt_complete_recovery();
            }
            if (!stop_worker_.load(std::memory_order_acquire)) {
                progressed = drain_one_egress() || progressed;
            }
            if (stop_worker_.load(std::memory_order_acquire) &&
                oe_queue_.size() == 0U && md_sink_->queue.size() == 0U) {
                break;
            }
            if (!progressed) {
                std::unique_lock lock(wake_mutex_);
                wake_.wait_for(lock, std::chrono::milliseconds{1});
            }
        }
        worker_running_.store(false, std::memory_order_release);
    }

    SorRuntime& runtime_;
    ResolvedDaemonVenueConfig config_;
    SorRuntime::EgressBuffer egress_;
    adapters::mockx::MockXFix44Profile fix_profile_;
    DaemonVenueTestSeams seams_;
    std::shared_ptr<SinkBridge> md_sink_;
    std::unique_ptr<adapters::MockXMdSession> md_session_;
    runtime::BoundedQueue<OrderEntryEvent> oe_queue_;

    mutable std::mutex state_mutex_;
    std::map<InstrumentId, std::optional<md::BookView>> books_;
    std::vector<InstrumentId> instrument_order_;
    MarketDataState current_md_{MarketDataState::Snapshotting};
    std::atomic<OrderEntryState> current_oe_{OrderEntryState::Disconnected};
    std::uint64_t adjacency_generation_{};
    std::string error_detail_;

    std::mutex wake_mutex_;
    std::condition_variable wake_;
    std::thread worker_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> stop_worker_{false};
    std::atomic<bool> worker_running_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> cancel_only_drain_{false};
    std::atomic<std::uint64_t> new_dispatches_{};
    std::atomic<std::uint64_t> cancel_dispatches_{};
};

[[nodiscard]] std::string json_escape(const std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8U);
    for (const char c : text) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

[[nodiscard]] std::string_view status_name(
    const wire::ApplianceStatus status) noexcept {
    switch (status) {
        case wire::ApplianceStatus::Bootstrapping: return "Bootstrapping";
        case wire::ApplianceStatus::RecoveryOnly: return "RecoveryOnly";
        case wire::ApplianceStatus::Ready: return "Ready";
        case wire::ApplianceStatus::Degraded: return "Degraded";
        case wire::ApplianceStatus::Maintenance: return "Maintenance";
        case wire::ApplianceStatus::Failed: return "Failed";
    }
    return "Unknown";
}

[[nodiscard]] telemetry::ReadinessState to_telemetry_readiness(
    const wire::ApplianceStatus status) noexcept {
    switch (status) {
        case wire::ApplianceStatus::Bootstrapping:
            return telemetry::ReadinessState::Bootstrapping;
        case wire::ApplianceStatus::RecoveryOnly:
            return telemetry::ReadinessState::RecoveryOnly;
        case wire::ApplianceStatus::Ready:
            return telemetry::ReadinessState::Ready;
        case wire::ApplianceStatus::Degraded:
        case wire::ApplianceStatus::Maintenance:
            return telemetry::ReadinessState::Degraded;
        case wire::ApplianceStatus::Failed:
            return telemetry::ReadinessState::Failed;
    }
    return telemetry::ReadinessState::Failed;
}

}  // namespace

adapters::mockx::MockXFix44Config resolve_mockx_fix44_profile(
    const std::string_view profile_name) {
    if (profile_name == "MockXFix44V1") {
        return adapters::mockx::MockXFix44Config{2U, 0U, 32U, "SX"};
    }
    if (profile_name == "MockXFix44Price4Qty3") {
        return adapters::mockx::MockXFix44Config{4U, 3U, 32U, "SX"};
    }
    throw DaemonStartupError(
        78,
        "unsupported order_entry_profile '" + std::string{profile_name} +
            "' (expected MockXFix44V1 or MockXFix44Price4Qty3)");
}

struct SorDaemon::Impl final : IManagementHandler {
    DaemonOptions options;
    std::filesystem::path state_dir;
    std::unique_ptr<persistence::ExclusiveFileLock> state_lock;
    std::unique_ptr<persistence::ExclusiveFileLock> commit_log_lock;
    std::unique_ptr<SorRuntime> runtime;
    std::vector<std::unique_ptr<IDaemonVenueSession>> venues;
    std::unique_ptr<ManagementServer> management_server;
    std::unique_ptr<SobpIngressServer> sobp_server;
    telemetry::SnapshotPublisher telemetry_pub;

    mutable std::mutex tuning_mutex;
    HostTuningOutcome coordinator_affinity;

    std::atomic<wire::ApplianceStatus> current_status{
        wire::ApplianceStatus::Bootstrapping};
    std::atomic<bool> started{false};
    std::atomic<bool> running_flag{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> stopped{false};
    std::atomic<std::uint64_t> telemetry_generation{0U};

    std::mutex stop_mutex;
    std::condition_variable stop_cv;
    std::thread supervisor;

    explicit Impl(DaemonOptions opts) : options(std::move(opts)) {}

    ~Impl() override { stop(); }

    [[nodiscard]] std::uint16_t locate_for(
        const InstrumentId instrument,
        const VenueId venue) const {
        for (const auto& binding : options.validated.route_bindings) {
            if (binding.instrument == instrument && binding.venue == venue &&
                binding.market_data_locate.has_value()) {
                return *binding.market_data_locate;
            }
        }
        if (instrument.value() == 0U ||
            instrument.value() > std::numeric_limits<std::uint16_t>::max()) {
            throw DaemonStartupError(
                78,
                "instrument id exceeds 16-bit ITCH stock_locate; configure routes.market_data_locate");
        }
        return static_cast<std::uint16_t>(instrument.value());
    }

    [[nodiscard]] std::filesystem::path render_quickfix_settings(
        const config::VenueConfiguration& venue) const {
        if (!venue.order_entry_endpoint.has_value()) {
            return {};
        }
        const auto ep = split_host_port(
            *venue.order_entry_endpoint, "order_entry_endpoint");
        const auto qf_root = state_dir / "quickfix";
        const auto store_dir =
            venue.quickfix_store_path.has_value()
                ? std::filesystem::path{*venue.quickfix_store_path}
                : (qf_root /
                   ("venue-" + std::to_string(venue.id.value()) + "-store"));
        const auto log_dir =
            qf_root / ("venue-" + std::to_string(venue.id.value()) + "-log");
        std::error_code ec;
        std::filesystem::create_directories(qf_root, ec);
        std::filesystem::create_directories(store_dir, ec);
        std::filesystem::create_directories(log_dir, ec);
        if (!std::filesystem::is_directory(store_dir, ec)) {
            throw DaemonStartupError(
                78,
                "cannot create QuickFIX FileStore directory: " +
                    store_dir.string());
        }

        const auto cfg_path =
            qf_root / ("venue-" + std::to_string(venue.id.value()) + ".cfg");
        std::ofstream out(cfg_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            throw DaemonStartupError(
                78,
                "cannot write QuickFIX settings file: " + cfg_path.string());
        }
        out << "[DEFAULT]\n"
            << "ConnectionType=initiator\n"
            << "ReconnectInterval=1\n"
            << "HeartBtInt=15\n"
            << "StartTime=00:00:00\n"
            << "EndTime=00:00:00\n"
            << "PersistMessages=Y\n"
            << "ResetOnLogon=N\n"
            << "ResetOnLogout=N\n"
            << "ResetOnDisconnect=N\n"
            << "FileStorePath=" << store_dir.generic_string() << "\n"
            << "FileLogPath=" << log_dir.generic_string() << "\n";
        if (venue.quickfix_dictionary_path.has_value()) {
            out << "UseDataDictionary=Y\n"
                << "DataDictionary="
                << std::filesystem::path{*venue.quickfix_dictionary_path}
                       .generic_string()
                << "\n";
        } else {
            out << "UseDataDictionary=N\n";
        }
        out << "\n[SESSION]\n"
            << "BeginString=FIX.4.4\n"
            << "SenderCompID=" << venue.sender_comp_id << "\n"
            << "TargetCompID=" << venue.target_comp_id << "\n"
            << "SocketConnectHost=" << ep.host << "\n"
            << "SocketConnectPort=" << ep.port << "\n";
        out.close();
        if (!out) {
            throw DaemonStartupError(
                78,
                "failed flushing QuickFIX settings file: " + cfg_path.string());
        }
        return cfg_path;
    }

    [[nodiscard]] ResolvedDaemonVenueConfig resolve_venue(
        const config::VenueConfiguration& venue) const {
        if (venue.market_data_profile != "MockXItchV1" &&
            venue.market_data_profile != "MockXITCH") {
            throw DaemonStartupError(
                78,
                "unsupported market_data_profile '" +
                    venue.market_data_profile +
                    "' (expected MockXItchV1 or MockXITCH)");
        }
        ResolvedDaemonVenueConfig resolved;
        resolved.venue = venue;
        resolved.fix_profile =
            resolve_mockx_fix44_profile(venue.order_entry_profile);
        resolved.session_epoch = venue.order_entry_session_epoch.value_or(1U);
        resolved.maximum_quote_age =
            venue.maximum_quote_age_ms.has_value()
                ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::milliseconds{*venue.maximum_quote_age_ms})
                : std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::seconds{30});

        const bool has_test_seams =
            options.venue_test_seams.contains(venue.id);
        if (venue.market_data_endpoint.has_value() || has_test_seams) {
            adapters::MockXMdSessionConfig md;
            md.adapter.feed.venue = venue.id;
            md.adapter.feed.channel = venue.market_data_channel_id;
            md.adapter.feed.profile = venue.market_data_profile_id;
            for (const auto& route : options.validated.routes) {
                if (route.venue != venue.id) {
                    continue;
                }
                md.adapter.instruments.push_back(
                    adapters::MockXInstrumentBinding{
                        locate_for(route.instrument, venue.id),
                        route.wire_symbol,
                        route.instrument,
                    });
            }
            if (venue.market_data_endpoint.has_value()) {
                const auto udp_ep = split_host_port(
                    *venue.market_data_endpoint, "market_data_endpoint");
                if (is_ipv4_multicast(udp_ep.host)) {
                    md.udp.bind_address = "0.0.0.0";
                    md.udp.multicast_group = udp_ep.host;
                    md.udp.multicast_interface =
                        venue.multicast_interface.value_or("0.0.0.0");
                } else {
                    md.udp.bind_address = udp_ep.host;
                    md.udp.multicast_group.clear();
                }
                md.udp.port = udp_ep.port;

                if (venue.glimpse_endpoint.has_value()) {
                    const auto gl = split_host_port(
                        *venue.glimpse_endpoint, "glimpse_endpoint");
                    md.glimpse.host = gl.host;
                    md.glimpse.port = gl.port;
                } else {
                    if (udp_ep.port == 65'535U) {
                        throw DaemonStartupError(
                            78,
                            "glimpse_endpoint is required when market_data_endpoint uses port 65535");
                    }
                    md.glimpse.host =
                        is_ipv4_multicast(udp_ep.host) ? "127.0.0.1"
                                                       : udp_ep.host;
                    md.glimpse.port = static_cast<std::uint16_t>(udp_ep.port + 1U);
                }
            }
            md.glimpse.username = venue.glimpse_username.value_or("GLIMP");
            if (venue.glimpse_password.has_value()) {
                md.glimpse.password = *venue.glimpse_password;
            } else if (venue.glimpse_password_env.has_value()) {
                const auto env_val = read_env_var(*venue.glimpse_password_env);
                if (!env_val.has_value()) {
                    throw DaemonStartupError(
                        78,
                        "missing GLIMPSE password environment variable '" +
                            *venue.glimpse_password_env + "' for venue " +
                            venue.name);
                }
                md.glimpse.password = *env_val;
            }
            resolved.market_data = std::move(md);
        }

        resolved.has_live_order_entry =
            venue.quickfix_settings_path.has_value() ||
            venue.order_entry_endpoint.has_value();
        if (venue.quickfix_settings_path.has_value()) {
            resolved.quickfix_settings_file =
                std::filesystem::path{*venue.quickfix_settings_path};
        } else if (
            venue.order_entry_endpoint.has_value() && !has_test_seams &&
            static_cast<bool>(options.live_order_entry_venue_factory)) {
            resolved.quickfix_settings_file = render_quickfix_settings(venue);
        }
        return resolved;
    }

    void write_ready_file() const noexcept {
        if (options.ready_file_path.empty()) {
            return;
        }
        try {
            std::error_code ec;
            if (options.ready_file_path.has_parent_path()) {
                std::filesystem::create_directories(
                    options.ready_file_path.parent_path(), ec);
            }
            const auto tmp = std::filesystem::path{
                options.ready_file_path.string() + ".tmp"};
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                return;
            }
            const auto st = current_status.load(std::memory_order_acquire);
            const std::string ingress_ep =
                sobp_server ? sobp_server->bound_endpoint() : std::string{};
            const std::string mgmt_ep =
                management_server ? management_server->bound_endpoint()
                                  : std::string{};
            out << "{\n"
                << "  \"status\": \"" << status_name(st) << "\",\n"
                << "  \"account_id\": \""
                << json_escape(options.validated.account_id) << "\",\n"
                << "  \"route_critical_sha256\": \""
                << json_escape(options.validated.route_critical_hash_hex)
                << "\",\n"
                << "  \"ingress_endpoint\": \"" << json_escape(ingress_ep)
                << "\",\n"
                << "  \"management_endpoint\": \"" << json_escape(mgmt_ep)
                << "\"\n"
                << "}\n";
            out.close();
            if (!out) {
                return;
            }
            std::filesystem::rename(tmp, options.ready_file_path, ec);
            if (ec) {
                std::filesystem::remove(options.ready_file_path, ec);
                ec.clear();
                std::filesystem::rename(tmp, options.ready_file_path, ec);
            }
        } catch (...) {
        }
    }

    void remove_ready_file() const noexcept {
        if (options.ready_file_path.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove(options.ready_file_path, ec);
        std::filesystem::remove(
            std::filesystem::path{options.ready_file_path.string() + ".tmp"},
            ec);
    }

    [[nodiscard]] wire::ApplianceStatus compute_status() const noexcept {
        if (!runtime || runtime->failed()) {
            return wire::ApplianceStatus::Failed;
        }
        for (const auto& v : venues) {
            if (v->failed()) {
                return wire::ApplianceStatus::Degraded;
            }
        }
        if (stop_requested.load(std::memory_order_acquire)) {
            return wire::ApplianceStatus::Maintenance;
        }
        if (runtime->recovery_pending()) {
            return wire::ApplianceStatus::RecoveryOnly;
        }
        try {
            const SorSnapshot snap = runtime->inspect();
            if (!snap.routing_enabled) {
                return wire::ApplianceStatus::RecoveryOnly;
            }
            bool any_venue_ready = false;
            for (const auto& v : venues) {
                const auto vr = v->live_readiness();
                if (vr.feed_ready && vr.order_entry_ready &&
                    !vr.failed_closed) {
                    any_venue_ready = true;
                    break;
                }
            }
            return any_venue_ready ? wire::ApplianceStatus::Ready
                                   : wire::ApplianceStatus::Degraded;
        } catch (...) {
            return wire::ApplianceStatus::Degraded;
        }
    }

    void refresh_status_and_telemetry() noexcept {
        if (!runtime) {
            return;
        }
        if (runtime->recovery_pending() &&
            !stop_requested.load(std::memory_order_acquire)) {
            for (auto& v : venues) {
                if (v->attempt_complete_recovery()) {
                    break;
                }
            }
        }
        const auto next = compute_status();
        const auto prev =
            current_status.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (sobp_server) {
                sobp_server->notify_status_changed();
            }
            write_ready_file();
        }

        try {
            const auto ctrl = runtime->inspect_control();
            telemetry::Snapshot snap{};
            snap.generation =
                telemetry_generation.fetch_add(1U, std::memory_order_relaxed) +
                1U;
            snap.monotonic_time_ns = steady_now_ns();
            snap.configuration_generation = ctrl.candidate_table_generation;
            snap.leadership_epoch = 1U;
            snap.readiness = to_telemetry_readiness(next);
            snap.routing_enabled =
                ctrl.routing_enabled &&
                !stop_requested.load(std::memory_order_acquire);
            snap.kill_switch_active = ctrl.kill_switch;
            snap.active_parents = ctrl.parents.size();
            snap.active_children = ctrl.children.size();
            snap.audit_latest_sequence = ctrl.last_ingress_sequence;
            const std::size_t count = std::min<std::size_t>(
                venues.size(), telemetry::kMaximumTelemetryVenues);
            snap.venue_count = static_cast<std::uint32_t>(count);
            for (std::size_t i = 0U; i < count; ++i) {
                const auto vr = venues[i]->live_readiness();
                auto& tv = snap.venues[i];
                tv.venue_id = vr.venue.value();
                tv.market_data_state =
                    static_cast<std::uint8_t>(vr.adapter_market_data_state);
                tv.order_entry_state =
                    static_cast<std::uint8_t>(vr.adapter_order_entry_state);
                tv.routable =
                    vr.feed_ready && vr.order_entry_ready && !vr.failed_closed;
                if (i < ctrl.venues.size()) {
                    tv.normal_tx_depth = static_cast<std::uint32_t>(
                        ctrl.venues[i].pending_normal_egress);
                    tv.cancel_tx_depth = static_cast<std::uint32_t>(
                        ctrl.venues[i].pending_cancel_egress);
                    tv.normal_credits = static_cast<std::uint32_t>(
                        ctrl.venues[i].available_normal_egress_credits);
                    tv.cancel_credits = static_cast<std::uint32_t>(
                        ctrl.venues[i].available_cancel_egress_credits);
                }
            }
            (void)telemetry_pub.try_publish(snap);
        } catch (...) {
        }
    }

    void supervisor_loop() noexcept {
        while (!stop_requested.load(std::memory_order_acquire)) {
            refresh_status_and_telemetry();
            if (runtime && runtime->failed()) {
                stop_requested.store(true, std::memory_order_release);
                stop_cv.notify_all();
                break;
            }
            std::unique_lock lock(stop_mutex);
            stop_cv.wait_for(
                lock, std::chrono::milliseconds{10}, [this] {
                    return stop_requested.load(std::memory_order_acquire);
                });
        }
    }

    [[nodiscard]] HostTuningStatus current_tuning() const {
        HostTuningStatus status;
        {
            std::lock_guard lock(tuning_mutex);
            status.coordinator_affinity = coordinator_affinity;
        }
        if (sobp_server) {
            status.io_affinity = sobp_server->io_affinity_outcome();
            status.socket_busy_poll = sobp_server->busy_poll_outcome();
        }
        return status;
    }

    [[nodiscard]] ManagementStatusSnapshot build_status_from_control(
        const RouterControlSnapshot& ctrl) const {
        ManagementStatusSnapshot s;
        s.appliance_status = current_status.load(std::memory_order_acquire);
        s.account_id = options.validated.account_id;
        s.device_id = options.validated.device_id.value_or("");
        s.route_critical_hash_hex = options.validated.route_critical_hash_hex;
        s.ingress_endpoint =
            sobp_server ? sobp_server->bound_endpoint() : std::string{};
        s.management_endpoint =
            management_server ? management_server->bound_endpoint()
                              : std::string{};
        s.recovery_pending = ctrl.recovery_pending;
        s.routing_enabled =
            ctrl.routing_enabled &&
            !stop_requested.load(std::memory_order_acquire);
        s.kill_switch_active = ctrl.kill_switch;
        s.failed = ctrl.failed;
        s.rib_revision = ctrl.rib_revision;
        s.candidate_table_generation = ctrl.candidate_table_generation;
        s.risk_generation = ctrl.risk_generation;
        s.last_ingress_sequence = ctrl.last_ingress_sequence;
        s.last_dispatch_attempt_id = ctrl.last_dispatch_attempt_id;
        std::uint32_t active_p = 0U;
        for (const auto& p : ctrl.parents) {
            if (p.state != ParentState::Filled &&
                p.state != ParentState::Canceled &&
                p.state != ParentState::Rejected) {
                ++active_p;
            }
        }
        std::uint32_t active_c = 0U;
        std::uint32_t ambig_c = 0U;
        for (const auto& c : ctrl.children) {
            if (!terminal_child_state(c.state)) {
                ++active_c;
            }
            if (c.state == ChildState::Ambiguous) {
                ++ambig_c;
            }
        }
        s.active_parents = active_p;
        s.active_children = active_c;
        s.ambiguous_children = ambig_c;
        s.recovery_unreconciled_children =
            static_cast<std::uint32_t>(ctrl.recovery_unreconciled_children);
        s.execution_dedup_capacity = ctrl.execution_dedup_capacity;
        s.execution_dedup_occupied = ctrl.execution_dedup_occupied;
        s.execution_dedup_reserved = ctrl.execution_dedup_reserved;
        s.execution_capacity_refusals = ctrl.execution_capacity_refusals;
        s.host_tuning = current_tuning();
        return s;
    }

    ManagementStatusSnapshot handle_get_status() override {
        refresh_status_and_telemetry();
        return build_status_from_control(runtime->inspect_control());
    }

    ManagementInspectSnapshot handle_inspect_router() override {
        refresh_status_and_telemetry();
        ManagementInspectSnapshot out;
        out.router = runtime->inspect_control();
        out.status = build_status_from_control(out.router);
        out.venue_adapters.reserve(venues.size());
        for (const auto& v : venues) {
            out.venue_adapters.push_back(v->live_readiness());
        }
        return out;
    }

    ManagementAdminResult handle_set_venue_admin(
        const VenueId venue,
        const AdminState state) override {
        ManagementAdminResult res;
        res.receipt = runtime->set_venue_admin(venue, state);
        refresh_status_and_telemetry();
        const auto ctrl = runtime->inspect_control();
        res.rib_revision = ctrl.rib_revision;
        res.candidate_table_generation = ctrl.candidate_table_generation;
        res.kill_switch_active = ctrl.kill_switch;
        res.routing_enabled = ctrl.routing_enabled;
        res.detail = res.receipt.accepted() ? "venue admin updated"
                                            : "venue admin rejected";
        return res;
    }

    ManagementAdminResult handle_set_kill_switch(
        const bool active,
        std::string reason) override {
        ManagementAdminResult res;
        if (reason.empty()) {
            reason = active ? "operator kill-switch on"
                            : "operator kill-switch off";
        }
        res.receipt = runtime->set_kill_switch(active, std::move(reason));
        refresh_status_and_telemetry();
        const auto ctrl = runtime->inspect_control();
        res.rib_revision = ctrl.rib_revision;
        res.candidate_table_generation = ctrl.candidate_table_generation;
        res.kill_switch_active = ctrl.kill_switch;
        res.routing_enabled = ctrl.routing_enabled;
        res.detail = res.receipt.accepted() ? "kill switch updated"
                                            : "kill switch rejected";
        return res;
    }

    void handle_request_shutdown() override { request_stop(); }

    void request_stop() noexcept {
        stop_requested.store(true, std::memory_order_release);
        stop_cv.notify_all();
    }

    void start() {
        bool expected = false;
        if (!started.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            throw DaemonStartupError(78, "SorDaemon::start() is one-shot");
        }
        if (!options.validated.persistence.has_value()) {
            throw DaemonStartupError(
                78, "live sorxd requires a 'persistence:' section in YAML");
        }
        if (!options.validated.daemon.has_value()) {
            throw DaemonStartupError(
                78, "live sorxd requires a 'daemon:' section in YAML");
        }

        const auto& persist = *options.validated.persistence;
        const auto& daemon_cfg = *options.validated.daemon;
        const std::filesystem::path journal_path{persist.journal_path};
        state_dir =
            daemon_cfg.state_directory.has_value()
                ? std::filesystem::path{*daemon_cfg.state_directory}
                : (journal_path.has_parent_path()
                       ? journal_path.parent_path()
                       : std::filesystem::current_path());

        std::error_code ec;
        std::filesystem::create_directories(state_dir, ec);
        if (journal_path.has_parent_path()) {
            std::filesystem::create_directories(
                journal_path.parent_path(), ec);
        }
        if (persist.checkpoint_path.has_value()) {
            const std::filesystem::path cp{*persist.checkpoint_path};
            if (cp.has_parent_path()) {
                std::filesystem::create_directories(cp.parent_path(), ec);
            }
        }
        if (!std::filesystem::is_directory(state_dir, ec)) {
            throw DaemonStartupError(
                78,
                "cannot access daemon state directory: " + state_dir.string());
        }

        // 1. Acquire cross-process exclusive ownership locks before touching
        //    any WAL, journal, checkpoint, or QuickFIX FileStore files.
        try {
            state_lock = std::make_unique<persistence::ExclusiveFileLock>(
                state_dir / "sorxd.lock");
            if (persist.commit_log_path.has_value() &&
                !options.custom_commit_log) {
                const std::filesystem::path cl_path{*persist.commit_log_path};
                const bool is_dev_node =
                    std::string_view{*persist.commit_log_path}.starts_with(
                        "/dev/");
                const std::filesystem::path lock_target =
                    is_dev_node ? (state_dir / "commit_log.lock")
                                : std::filesystem::path{
                                      cl_path.string() + ".lock"};
                if (lock_target.has_parent_path()) {
                    std::filesystem::create_directories(
                        lock_target.parent_path(), ec);
                }
                commit_log_lock =
                    std::make_unique<persistence::ExclusiveFileLock>(
                        lock_target);
            }
        } catch (const persistence::JournalLockError& ex) {
            throw DaemonStartupError(75, ex.what());
        } catch (const std::exception& ex) {
            throw DaemonStartupError(78, ex.what());
        }

        // 2. Validate venue profiles/transports & build WireIdentityFactory
        //    before opening SorRuntime so fail-closed config checks never
        //    mutate persistence files.
        std::vector<ResolvedDaemonVenueConfig> resolved_venues;
        resolved_venues.reserve(options.validated.venues.size());
        std::vector<adapters::mockx::MockXFix44WireIdentityBinding> bindings;
        bindings.reserve(options.validated.venues.size());
        for (const auto& venue : options.validated.venues) {
            auto rv = resolve_venue(venue);
            if (rv.has_live_order_entry &&
                !options.venue_test_seams.contains(venue.id) &&
                !options.live_order_entry_venue_factory) {
                throw DaemonStartupError(
                    78,
                    "venue '" + venue.name +
                        "' configures live FIX 4.4 order entry; rebuild sorxd with -DSORX_ENABLE_QUICKFIX=ON");
            }
            bindings.push_back(adapters::mockx::MockXFix44WireIdentityBinding{
                adapters::WireProfileIdentity{
                    venue.id,
                    venue.order_entry_profile_id,
                    venue.order_entry_profile,
                    venue.order_entry_session_identity,
                    venue.dictionary_identity,
                    venue.sender_comp_id,
                    venue.target_comp_id,
                },
                rv.fix_profile,
            });
            resolved_venues.push_back(std::move(rv));
        }
        const auto wire_factory =
            std::make_shared<adapters::mockx::MockXFix44WireIdentityFactory>(
                std::move(bindings));

        // 3. Open optional synchronous commit log and construct SorRuntime.
        std::unique_ptr<recorder::ICommitLog> commit_log =
            std::move(options.custom_commit_log);
        if (!commit_log && persist.commit_log_path.has_value()) {
            const std::filesystem::path cl_path{*persist.commit_log_path};
            if (std::string_view{*persist.commit_log_path}.starts_with(
                    "/dev/") &&
                !std::filesystem::exists(cl_path, ec)) {
                throw DaemonStartupError(
                    78,
                    "commit_log_path device does not exist: " +
                        *persist.commit_log_path);
            }
            recorder::CommitLogConfiguration cl_cfg{};
            cl_cfg.capacity = persist.commit_log_slots;
            cl_cfg.cancel_reserved_capacity = persist.cancel_reserved_slots;
            cl_cfg.reconciliation_reserved_capacity =
                persist.reconciliation_reserved_slots;
            auto file_log = std::make_unique<recorder::FileCommitLog>(
                cl_path, cl_cfg, true);
            if (!file_log->is_open()) {
                throw DaemonStartupError(
                    78,
                    "unable to open commit_log_path: " +
                        *persist.commit_log_path);
            }
            commit_log = std::move(file_log);
        }

        RuntimeConfiguration rt_cfg;
        rt_cfg.validated = options.validated;
        rt_cfg.journal_path = journal_path;
        if (persist.checkpoint_path.has_value()) {
            rt_cfg.checkpoint_path =
                std::filesystem::path{*persist.checkpoint_path};
        }
        const auto requested_coord_cpu = daemon_cfg.coordinator_cpu;
        rt_cfg.on_coordinator_thread_start = [this, requested_coord_cpu]() {
            const auto outcome =
                apply_current_thread_cpu_affinity(requested_coord_cpu);
            std::lock_guard lock(tuning_mutex);
            coordinator_affinity = outcome;
        };

        try {
            runtime = std::make_unique<SorRuntime>(
                std::move(rt_cfg), wire_factory, std::move(commit_log));
        } catch (const persistence::JournalLockError& ex) {
            throw DaemonStartupError(75, ex.what());
        } catch (const std::exception& ex) {
            throw DaemonStartupError(78, ex.what());
        }

        current_status.store(
            wire::ApplianceStatus::RecoveryOnly, std::memory_order_release);

        try {
            // 4. Construct per-venue sessions and conservatively reconcile
            //    recovered children while SorRuntime remains RecoveryOnly.
            venues.reserve(resolved_venues.size());
            for (auto& rv : resolved_venues) {
                const auto seam_it = options.venue_test_seams.find(rv.venue.id);
                if (seam_it != options.venue_test_seams.end()) {
                    venues.push_back(
                        std::make_unique<AdapterDaemonVenueSession>(
                            *runtime, std::move(rv), seam_it->second));
                } else if (rv.has_live_order_entry) {
                    venues.push_back(
                        options.live_order_entry_venue_factory(*runtime, rv));
                } else {
                    venues.push_back(
                        std::make_unique<AdapterDaemonVenueSession>(
                            *runtime, std::move(rv), DaemonVenueTestSeams{}));
                }
            }
            for (auto& v : venues) {
                if (!v->reconcile_recovered_children()) {
                    throw DaemonStartupError(
                        78,
                        "failed conservative child reconciliation on startup");
                }
            }

            // 5. Bind & start Management IPC and Northbound SOBP v1 servers,
            //    then start venue sessions.
            if (daemon_cfg.management_listen.has_value()) {
                management_server = std::make_unique<ManagementServer>(
                    *daemon_cfg.management_listen, *this);
                management_server->start();
            }

            SobpIngressConfig sobp_cfg;
            sobp_cfg.listen_endpoint = daemon_cfg.ingress_listen;
            sobp_cfg.expected_account_id = options.validated.account_id;
            sobp_cfg.max_active_parents =
                options.validated.core.capacities.parents;
            sobp_cfg.report_queue_capacity =
                std::max<std::size_t>(256U, options.validated.ingress_capacity);
            sobp_cfg.default_venue_id =
                options.validated.venues.empty()
                    ? 1U
                    : options.validated.venues.front().id.value();
            sobp_cfg.io_cpu = daemon_cfg.io_cpu;
            sobp_cfg.socket_busy_poll_us = daemon_cfg.socket_busy_poll_us;
            sobp_server = std::make_unique<SobpIngressServer>(
                *runtime,
                std::move(sobp_cfg),
                [this] {
                    return current_status.load(std::memory_order_acquire);
                });
            runtime->set_report_sink(*sobp_server);
            sobp_server->start();

            for (auto& v : venues) {
                if (!v->start()) {
                    const auto snap = v->live_readiness();
                    throw DaemonStartupError(
                        78,
                        "venue '" + snap.name + "' failed to start: " +
                            snap.last_error_detail);
                }
            }

            running_flag.store(true, std::memory_order_release);
            refresh_status_and_telemetry();
            write_ready_file();
            supervisor = std::thread([this] { supervisor_loop(); });
        } catch (const DaemonStartupError&) {
            stop();
            throw;
        } catch (const std::exception& ex) {
            stop();
            throw DaemonStartupError(78, ex.what());
        }
    }

    int wait_until_stopped() {
        {
            std::unique_lock lock(stop_mutex);
            stop_cv.wait(lock, [this] {
                return stop_requested.load(std::memory_order_acquire) ||
                       !running_flag.load(std::memory_order_acquire);
            });
        }
        const bool had_fatal = runtime && runtime->failed();
        stop();
        return had_fatal ? 70 : 0;
    }

    void stop() noexcept {
        bool expected = false;
        if (!stopped.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
            return;
        }
        stop_requested.store(true, std::memory_order_release);
        current_status.store(
            wire::ApplianceStatus::Maintenance, std::memory_order_release);
        stop_cv.notify_all();

        // 1. Block new northbound orders immediately while allowing queued
        //    cancels to drain to connected venues.
        if (sobp_server) {
            sobp_server->set_accepting_new_orders(false);
        }
        if (supervisor.joinable()) {
            supervisor.join();
        }

        // 2. Drain pending cancel egress across ready venues within bounded
        //    shutdown_drain_timeout_ms.
        const std::uint32_t drain_ms =
            options.validated.daemon.has_value()
                ? options.validated.daemon->shutdown_drain_timeout_ms
                : 2'000U;
        for (auto& v : venues) {
            v->begin_shutdown_cancel_drain();
        }
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds{drain_ms};
        for (auto& v : venues) {
            const auto now = std::chrono::steady_clock::now();
            const auto remaining =
                now < deadline
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - now)
                    : std::chrono::milliseconds{0};
            (void)v->drain_pending_cancels(remaining);
        }

        // 3. Stop northbound listener, venue transports, and detach report
        //    sink barrier before flushing final durable checkpoint.
        if (sobp_server) {
            sobp_server->stop();
        }
        for (auto& v : venues) {
            v->stop();
        }
        venues.clear();

        if (runtime) {
            try {
                runtime->clear_report_sink();
            } catch (...) {
            }
            try {
                (void)runtime->flush_checkpoint();
            } catch (...) {
            }
        }
        sobp_server.reset();

        if (management_server) {
            management_server->stop();
            management_server.reset();
        }
        remove_ready_file();

        runtime.reset();
        commit_log_lock.reset();
        state_lock.reset();
        running_flag.store(false, std::memory_order_release);
    }
};

SorDaemon::SorDaemon(DaemonOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

SorDaemon::~SorDaemon() = default;

void SorDaemon::start() { impl_->start(); }
int SorDaemon::wait_until_stopped() { return impl_->wait_until_stopped(); }
int SorDaemon::run() {
    start();
    return wait_until_stopped();
}
void SorDaemon::request_stop() noexcept { impl_->request_stop(); }
void SorDaemon::stop() noexcept { impl_->stop(); }
bool SorDaemon::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}
protocol::sobp_v1::ApplianceStatus SorDaemon::appliance_status()
    const noexcept {
    return impl_->current_status.load(std::memory_order_acquire);
}
std::string SorDaemon::bound_ingress_endpoint() const {
    return impl_->sobp_server ? impl_->sobp_server->bound_endpoint()
                              : std::string{};
}
std::string SorDaemon::bound_management_endpoint() const {
    return impl_->management_server
               ? impl_->management_server->bound_endpoint()
               : std::string{};
}
HostTuningStatus SorDaemon::host_tuning_status() const {
    return impl_->current_tuning();
}
const telemetry::SnapshotPublisher& SorDaemon::telemetry_publisher()
    const noexcept {
    return impl_->telemetry_pub;
}
SorRuntime& SorDaemon::runtime() noexcept { return *impl_->runtime; }
IDaemonVenueSession* SorDaemon::venue_session(const VenueId venue) noexcept {
    for (auto& v : impl_->venues) {
        if (v->venue_id() == venue) {
            return v.get();
        }
    }
    return nullptr;
}

}  // namespace sorx::appliance
