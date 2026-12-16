#include "sorx/appliance/quickfix_daemon_venue.hpp"

#include "sorx/adapters/mockx_venue_runtime.hpp"

#include <stdexcept>
#include <utility>

namespace sorx::appliance {
namespace {

class QuickFixDaemonVenueSession final : public IDaemonVenueSession {
public:
    QuickFixDaemonVenueSession(
        SorRuntime& runtime,
        const ResolvedDaemonVenueConfig& resolved)
        : venue_id_(resolved.venue.id),
          venue_name_(resolved.venue.name),
          venue_runtime_(runtime, build_config(resolved)) {}

    [[nodiscard]] VenueId venue_id() const noexcept override {
        return venue_id_;
    }

    [[nodiscard]] bool reconcile_recovered_children() override {
        return venue_runtime_.reconcile_recovered_children();
    }

    [[nodiscard]] bool start() override { return venue_runtime_.start(); }

    void begin_shutdown_cancel_drain() noexcept override {
        venue_runtime_.begin_shutdown_cancel_drain();
    }

    [[nodiscard]] bool drain_pending_cancels(
        const std::chrono::milliseconds timeout) noexcept override {
        return venue_runtime_.drain_pending_cancels(timeout);
    }

    void stop() noexcept override { venue_runtime_.stop(); }

    [[nodiscard]] bool attempt_complete_recovery() override {
        return venue_runtime_.attempt_complete_recovery();
    }

    [[nodiscard]] bool failed() const noexcept override {
        return venue_runtime_.failed();
    }

    [[nodiscard]] VenueLiveReadinessSnapshot live_readiness() const override {
        const auto view = venue_runtime_.adjacency_view();
        const auto counters = venue_runtime_.counters();
        VenueLiveReadinessSnapshot snap;
        snap.venue = venue_id_;
        snap.name = venue_name_;
        if (view) {
            snap.feed_ready = view->feed_ready;
            snap.order_entry_ready = view->order_entry_ready;
            snap.failed_closed = view->failed_closed;
            snap.adapter_market_data_state = view->market_data_state;
            snap.adapter_order_entry_state = view->order_entry_state;
            snap.adjacency_generation = view->generation;
        }
        snap.new_dispatches = counters.new_dispatches;
        snap.cancel_dispatches = counters.cancel_dispatches;
        snap.local_udp_port = venue_runtime_.local_udp_port();
        snap.last_error_detail = venue_runtime_.last_error_detail();
        return snap;
    }

private:
    [[nodiscard]] static adapters::MockXVenueRuntimeConfig build_config(
        const ResolvedDaemonVenueConfig& resolved) {
        if (!resolved.market_data.has_value()) {
            throw DaemonStartupError(
                78,
                "venue '" + resolved.venue.name +
                    "' requires market_data_endpoint alongside live FIX order entry");
        }
        if (resolved.quickfix_settings_file.empty()) {
            throw DaemonStartupError(
                78,
                "venue '" + resolved.venue.name +
                    "' has no QuickFIX settings file or order_entry_endpoint");
        }
        adapters::MockXVenueRuntimeConfig cfg;
        cfg.market_data = *resolved.market_data;
        cfg.order_entry.venue = resolved.venue.id;
        cfg.order_entry.session_epoch = resolved.session_epoch;
        cfg.order_entry.settings_file = resolved.quickfix_settings_file;
        cfg.order_entry.identity = adapters::quickfix::QuickFixSessionIdentity{
            "FIX.4.4",
            resolved.venue.sender_comp_id,
            resolved.venue.target_comp_id,
            {},
        };
        cfg.order_entry.profile = resolved.fix_profile;
        cfg.maximum_quote_age = resolved.maximum_quote_age;
        cfg.automatically_complete_recovery = true;
        return cfg;
    }

    VenueId venue_id_;
    std::string venue_name_;
    adapters::MockXVenueRuntime venue_runtime_;
};

}  // namespace

DaemonVenueFactory make_quickfix_daemon_venue_factory() {
    return [](SorRuntime& runtime, const ResolvedDaemonVenueConfig& config)
               -> std::unique_ptr<IDaemonVenueSession> {
        return std::make_unique<QuickFixDaemonVenueSession>(runtime, config);
    };
}

}  // namespace sorx::appliance
