#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/adapters/mockx_fix44.hpp"
#include "sorx/recorder/flight_recorder.hpp"
#include "sorx/runtime.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace sorx;
namespace mx = sorx::adapters::mockx;

constexpr VenueId kVenue{1U};
constexpr InstrumentId kInstrument{7U};
constexpr std::uint64_t kEpoch = 11U;
constexpr std::size_t kFixedActiveSet = 8U;
constexpr std::size_t kSamplePairs = 32U;  // 32 fill cycles + 32 cancel cycles = 64 completions

struct StageMetrics final {
    const char* medium{};
    std::size_t target_retained{};
    double submit_mean_us{};
    double submit_p50_us{};
    double submit_p95_us{};
    double fill_mean_us{};
    double fill_p50_us{};
    double fill_p95_us{};
    double cancel_mean_us{};
    double cancel_p50_us{};
    double cancel_p95_us{};
};

double percentile(std::vector<double> samples, const double p) {
    assert(!samples.empty());
    std::sort(samples.begin(), samples.end());
    const double rank = p * static_cast<double>(samples.size() - 1U);
    const auto index = static_cast<std::size_t>(rank);
    return samples[index];
}

double mean_of(const std::vector<double>& samples) {
    assert(!samples.empty());
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    return sum / static_cast<double>(samples.size());
}

RuntimeConfiguration make_bench_config(const std::filesystem::path& journal_path) {
    config::ValidatedConfiguration validated;
    validated.schema_version = 1U;
    validated.account_id = "retained-history-benchmark";
    validated.ingress_capacity = 256U;
    validated.core.maximum_aggressive_venues = 1U;
    validated.core.risk.generation = 1U;
    validated.core.capacities.parents = 128U;
    validated.core.capacities.completed_parents = 4096U;
    validated.core.capacities.archived_children = 8192U;
    validated.core.capacities.executions = 24576U;

    const InstrumentRiskLimit inst_limit{
        kInstrument,
        true,
        Quantity{1'000U},
        Quantity{1'000U},
        Notional{10'000'000U},
        Notional{10'000'000U},
        Price{1U},
        Price{10'000U},
        128U,
        128U,
        Quantity{100'000U},
    };
    const VenueRiskLimit venue_limit{kVenue, true, Quantity{100'000U}};
    validated.core.algorithms.push_back({kInstrument, RoutingAlgorithm::PricePriority});
    validated.core.risk.instruments.push_back(inst_limit);
    validated.core.risk.venues.push_back(venue_limit);
    validated.instruments.push_back({kInstrument, "ALPHA", inst_limit});
    validated.venues.push_back(config::VenueConfiguration{
        kVenue,
        "VENUE_1",
        AdminState::Up,
        venue_limit,
        64U,
        64U,
        32U,
        32U,
        ChannelId{1U},
        ProfileId{1U},
        ProfileId{301U},
        "MockXItchV1",
        "MD-SESSION-1",
        "MockXFix44V1",
        "OE-SESSION-1",
        "FIX44-MOCKX-2026",
        "SORX-1",
        "MOCKX-1",
        std::nullopt,
        std::nullopt,
        std::nullopt,
    });
    validated.routes.push_back(RouteConfig{
        kVenue,
        kInstrument,
        "VENUE_1",
        "ALPHA",
        "ALPHA_1",
        *RationalConversion::create(1U, 1U),
        *RationalConversion::create(1U, 1U),
        VenueCapabilities{true, true},
        Quantity{1'000U},
        1U,
        1U,
        10U,
        AdminState::Up,
    });
    validated.route_critical_hash = config::compute_route_critical_hash(validated);
    validated.route_critical_hash_hex = config::sha256_hex(validated.route_critical_hash);

    RuntimeConfiguration cfg;
    cfg.validated = std::move(validated);
    cfg.journal_path = journal_path;
    cfg.checkpoint_interval_batches = 100'000U;
    return cfg;
}

std::shared_ptr<const adapters::WireIdentityFactory> make_wire_factory(
    const config::ValidatedConfiguration& validated) {
    const auto& v = validated.venues.front();
    std::vector<mx::MockXFix44WireIdentityBinding> bindings{{
        adapters::WireProfileIdentity{
            v.id,
            v.order_entry_profile_id,
            v.order_entry_profile,
            v.order_entry_session_identity,
            v.dictionary_identity,
            v.sender_comp_id,
            v.target_comp_id,
        },
        mx::MockXFix44Config{2U, 0U, 32U, "SX"},
    }};
    return std::make_shared<mx::MockXFix44WireIdentityFactory>(std::move(bindings));
}

void publish_ready_book(SorRuntime& runtime) {
    md::BookView book;
    book.venue = kVenue;
    book.channel = ChannelId{1U};
    book.profile = ProfileId{1U};
    book.instrument = kInstrument;
    book.feed_session_epoch = 1U;
    book.recovery_generation = 1U;
    book.view_generation = 1U;
    book.last_applied_sequence = 10U;
    book.next_sequence = 11U;
    book.local_receive_time_ns = 100U;
    book.local_publication_time_ns = 101U;
    book.feed_state = MarketDataState::Live;
    book.trading_state = InstrumentState::Trading;
    assert(book.push_bid({Price{99}, Quantity{10'000U}, 1U}));
    assert(book.push_ask({Price{100}, Quantity{10'000U}, 1U}));
    assert(book.valid());

    assert(runtime.publish(OrderEntrySessionEvent{kVenue, kEpoch, OrderEntryState::Ready}));
    assert(runtime.publish(RuntimeViewPublishedEvent{
        kInstrument,
        CandidateRuntimeView{
            kVenue,
            1U,
            book,
            MarketDataState::Live,
            OrderEntryState::Ready,
            EgressState::Ready,
            InstrumentState::Trading,
            true,
            true,
            true,
        }}));
}

adapters::LocalDispatchResult make_local_accepted(
    const ChildOrderId child,
    const adapters::DispatchAttemptKind kind,
    const std::uint64_t attempt_id,
    std::string wire_id) {
    adapters::LocalDispatchResult res;
    res.child = child;
    res.state = adapters::LocalDispatchState::AcceptedLocally;
    res.kind = kind;
    res.attempt_id = attempt_id;
    res.venue = kVenue;
    res.session_epoch = kEpoch;
    res.wire_order_id = std::move(wire_id);
    return res;
}

void complete_ioc_one_lot(
    SorRuntime& runtime,
    SorRuntime::EgressBuffer& buffer,
    const std::uint64_t id_num,
    double* submit_us = nullptr,
    double* fill_us = nullptr) {
    const ParentOrder order{
        ParentOrderId{id_num},
        kInstrument,
        Side::Buy,
        Quantity{1U},
        Price{100},
        RoutingIntent::AggressiveIOC,
    };
    const auto t0 = std::chrono::steady_clock::now();
    const auto receipt = runtime.submit(order);
    const auto t1 = std::chrono::steady_clock::now();
    assert(receipt.accepted());
    if (submit_us) {
        *submit_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    }

    const auto* eff = runtime.poll_egress_into(buffer);
    assert(eff && std::holds_alternative<DispatchNewEffect>(*eff));
    const auto& sent = std::get<DispatchNewEffect>(*eff).intent;
    assert(runtime.publish(LocalDispatchEvent{make_local_accepted(
        sent.child, adapters::DispatchAttemptKind::New, sent.dispatch_attempt_id, sent.wire_order_id)}));

    adapters::NormalizedExecutionReport fill;
    fill.venue = kVenue;
    fill.session_epoch = kEpoch;
    fill.wire_order_id = sent.wire_order_id;
    fill.execution_id = "BENCH-FILL-" + std::to_string(id_num);
    fill.durable_report_key = fill.execution_id;
    fill.kind = adapters::ExecutionKind::Trade;
    fill.status = adapters::NormalizedOrderStatus::Filled;
    fill.last_quantity = Quantity{1U};
    fill.last_price = Price{100};
    fill.cumulative_quantity = Quantity{1U};
    fill.leaves_quantity = Quantity{};

    const auto f0 = std::chrono::steady_clock::now();
    const bool ok = runtime.publish(ExecutionReportEvent{std::move(fill)});
    const auto f1 = std::chrono::steady_clock::now();
    assert(ok);
    if (fill_us) {
        *fill_us = std::chrono::duration<double, std::micro>(f1 - f0).count();
    }
}

void complete_gtc_cancel_one_lot(
    SorRuntime& runtime,
    SorRuntime::EgressBuffer& buffer,
    const std::uint64_t id_num,
    double& submit_us,
    double& cancel_us) {
    const ParentOrder order{
        ParentOrderId{id_num},
        kInstrument,
        Side::Buy,
        Quantity{1U},
        Price{98},
        RoutingIntent::PassiveGTC,
    };
    const auto s0 = std::chrono::steady_clock::now();
    const auto receipt = runtime.submit(order);
    const auto s1 = std::chrono::steady_clock::now();
    assert(receipt.accepted());
    submit_us = std::chrono::duration<double, std::micro>(s1 - s0).count();

    const auto* eff = runtime.poll_egress_into(buffer);
    assert(eff && std::holds_alternative<DispatchNewEffect>(*eff));
    const auto& sent = std::get<DispatchNewEffect>(*eff).intent;
    const std::string new_wire = sent.wire_order_id;
    assert(runtime.publish(LocalDispatchEvent{make_local_accepted(
        sent.child, adapters::DispatchAttemptKind::New, sent.dispatch_attempt_id, new_wire)}));

    adapters::NormalizedExecutionReport ack;
    ack.venue = kVenue;
    ack.session_epoch = kEpoch;
    ack.wire_order_id = new_wire;
    ack.execution_id = "BENCH-ACK-" + std::to_string(id_num);
    ack.durable_report_key = ack.execution_id;
    ack.kind = adapters::ExecutionKind::Acknowledged;
    ack.status = adapters::NormalizedOrderStatus::Working;
    ack.cumulative_quantity = Quantity{};
    ack.leaves_quantity = Quantity{1U};
    assert(runtime.publish(ExecutionReportEvent{std::move(ack)}));

    const auto c0 = std::chrono::steady_clock::now();
    const auto cxl_receipt = runtime.cancel(order.id);
    const auto c1 = std::chrono::steady_clock::now();
    assert(cxl_receipt.accepted());
    cancel_us = std::chrono::duration<double, std::micro>(c1 - c0).count();

    const auto* cxl_eff = runtime.poll_egress_into(buffer);
    assert(cxl_eff && std::holds_alternative<DispatchCancelEffect>(*cxl_eff));
    const auto& cxl = std::get<DispatchCancelEffect>(*cxl_eff).intent;
    assert(runtime.publish(LocalDispatchEvent{make_local_accepted(
        cxl.child, adapters::DispatchAttemptKind::Cancel, cxl.dispatch_attempt_id, cxl.cancel_wire_order_id)}));

    adapters::NormalizedExecutionReport cxl_done;
    cxl_done.venue = kVenue;
    cxl_done.session_epoch = kEpoch;
    cxl_done.wire_order_id = new_wire;
    cxl_done.execution_id = "BENCH-CXL-" + std::to_string(id_num);
    cxl_done.durable_report_key = cxl_done.execution_id;
    cxl_done.kind = adapters::ExecutionKind::Canceled;
    cxl_done.status = adapters::NormalizedOrderStatus::Canceled;
    cxl_done.cumulative_quantity = Quantity{};
    cxl_done.leaves_quantity = Quantity{};
    assert(runtime.publish(ExecutionReportEvent{std::move(cxl_done)}));
}

void print_stage_row(const StageMetrics& m) {
    std::printf(
        "| %s | %zu | %zu | %.1f / %.1f / %.1f | %.1f / %.1f / %.1f | %.1f / %.1f / %.1f |\n",
        m.medium,
        kFixedActiveSet,
        m.target_retained,
        m.submit_p50_us, m.submit_p95_us, m.submit_mean_us,
        m.fill_p50_us, m.fill_p95_us, m.fill_mean_us,
        m.cancel_p50_us, m.cancel_p95_us, m.cancel_mean_us);
    std::fflush(stdout);
}

std::array<StageMetrics, 2U> run_medium_benchmark(
    const bool use_fram,
    const std::string_view suffix = {}) {
    const auto journal_path = use_fram
        ? std::filesystem::path{}
        : (std::filesystem::temp_directory_path() /
           ("sorx-retained-history-bench" + std::string{suffix} + ".journal"));
    std::error_code ignored;
    if (!use_fram) {
        std::filesystem::remove(journal_path, ignored);
        std::filesystem::remove(journal_path.string() + ".lock", ignored);
        std::filesystem::remove(journal_path.string() + ".checkpoint", ignored);
    }

    auto cfg = make_bench_config(journal_path);
    auto factory = make_wire_factory(cfg.validated);
    std::vector<std::byte> fram_bytes;
    std::unique_ptr<recorder::ICommitLog> commit_log;
    if (use_fram) {
        // TransitionJournal::can_admit_new requires 2x the packed base image to fit
        // in normal_capacity (~7,600 slots at 4,000 retained orders); size to 65,536
        // slots so 4,000-order samples measure steady-state RingFRAM delta commits
        // rather than 95%-full ring compaction thrashing on every batch.
        constexpr std::size_t kBenchFramSlots = 65536U;
        fram_bytes.resize(kBenchFramSlots * recorder::kRingFramSlotBytes);
        commit_log = std::make_unique<recorder::RingFramCommitLog>(fram_bytes, 256U, 128U, false);
    }

    std::array<StageMetrics, 2U> results{};
    {
        SorRuntime runtime(std::move(cfg), factory, std::move(commit_log));
        auto buffer = runtime.prepare_egress(kVenue);
        publish_ready_book(runtime);
        assert(runtime.complete_recovery());
        if (use_fram) {
            // Warm the caller <-> coordinator thread pair via read-only trace()
            // before timing so the 1,000-order stage (~50 ms) runs on the same
            // promoted OS core/P-state as the 4,000-order stage without mutating state.
            const ParentOrder probe{
                ParentOrderId{999'999U}, kInstrument, Side::Buy,
                Quantity{1U}, Price{100}, RoutingIntent::AggressiveIOC};
            const auto warm_start = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - warm_start <
                   std::chrono::milliseconds{80}) {
                assert(runtime.trace(probe).decision.accepted());
            }
        }

        // Establish the fixed active set of 8 working PassiveGTC orders.
        std::uint64_t next_id = 1U;
        std::vector<std::string> resting_wires;
        std::vector<ParentOrderId> resting_ids;
        for (std::size_t i = 0; i < kFixedActiveSet; ++i) {
            const ParentOrder gtc{
                ParentOrderId{next_id++}, kInstrument, Side::Buy,
                Quantity{1U}, Price{98}, RoutingIntent::PassiveGTC};
            assert(runtime.submit(gtc).accepted());
            const auto* eff = runtime.poll_egress_into(buffer);
            assert(eff);
            const auto& sent = std::get<DispatchNewEffect>(*eff).intent;
            const std::string wire = sent.wire_order_id;
            assert(runtime.publish(LocalDispatchEvent{make_local_accepted(
                sent.child, adapters::DispatchAttemptKind::New, sent.dispatch_attempt_id, wire)}));
            adapters::NormalizedExecutionReport ack;
            ack.venue = kVenue;
            ack.session_epoch = kEpoch;
            ack.wire_order_id = wire;
            ack.execution_id = "ACTIVE-ACK-" + std::to_string(i);
            ack.durable_report_key = ack.execution_id;
            ack.kind = adapters::ExecutionKind::Acknowledged;
            ack.status = adapters::NormalizedOrderStatus::Working;
            ack.cumulative_quantity = Quantity{};
            ack.leaves_quantity = Quantity{1U};
            assert(runtime.publish(ExecutionReportEvent{std::move(ack)}));
            resting_wires.push_back(wire);
            resting_ids.push_back(gtc.id);
        }

        std::size_t completed_retained = 0U;
        const std::array<std::size_t, 2U> targets{1'000U, 4'000U};
        for (std::size_t stage = 0; stage < targets.size(); ++stage) {
            const std::size_t warmup_goal = targets[stage] - kSamplePairs;
            while (completed_retained < warmup_goal) {
                complete_ioc_one_lot(runtime, buffer, next_id++);
                ++completed_retained;
            }

            std::vector<double> submit_samples;
            std::vector<double> fill_samples;
            std::vector<double> cancel_samples;
            submit_samples.reserve(2U * kSamplePairs);
            fill_samples.reserve(kSamplePairs);
            cancel_samples.reserve(kSamplePairs);

            for (std::size_t i = 0; i < kSamplePairs; ++i) {
                double s_ioc{}, f_ioc{};
                complete_ioc_one_lot(runtime, buffer, next_id++, &s_ioc, &f_ioc);
                submit_samples.push_back(s_ioc);
                fill_samples.push_back(f_ioc);
                ++completed_retained;

                double s_gtc{}, c_gtc{};
                complete_gtc_cancel_one_lot(runtime, buffer, next_id++, s_gtc, c_gtc);
                submit_samples.push_back(s_gtc);
                cancel_samples.push_back(c_gtc);
                ++completed_retained;
            }

            results[stage] = StageMetrics{
                use_fram ? "RingFRAM" : "FileJournal",
                targets[stage],
                mean_of(submit_samples),
                percentile(submit_samples, 0.50),
                percentile(submit_samples, 0.95),
                mean_of(fill_samples),
                percentile(fill_samples, 0.50),
                percentile(fill_samples, 0.95),
                mean_of(cancel_samples),
                percentile(cancel_samples, 0.50),
                percentile(cancel_samples, 0.95),
            };
            print_stage_row(results[stage]);
        }

        // Cleanly cancel the fixed active set and verify zero residual open risk.
        for (std::size_t i = 0; i < kFixedActiveSet; ++i) {
            assert(runtime.cancel(resting_ids[i]).accepted());
            const auto* eff = runtime.poll_egress_into(buffer);
            assert(eff);
            const auto& cxl = std::get<DispatchCancelEffect>(*eff).intent;
            assert(runtime.publish(LocalDispatchEvent{make_local_accepted(
                cxl.child, adapters::DispatchAttemptKind::Cancel, cxl.dispatch_attempt_id, cxl.cancel_wire_order_id)}));
            adapters::NormalizedExecutionReport done;
            done.venue = kVenue;
            done.session_epoch = kEpoch;
            done.wire_order_id = resting_wires[i];
            done.execution_id = "ACTIVE-CXL-" + std::to_string(i);
            done.durable_report_key = done.execution_id;
            done.kind = adapters::ExecutionKind::Canceled;
            done.status = adapters::NormalizedOrderStatus::Canceled;
            done.cumulative_quantity = Quantity{};
            done.leaves_quantity = Quantity{};
            assert(runtime.publish(ExecutionReportEvent{std::move(done)}));
        }

        const auto snap = runtime.inspect();
        assert(!runtime.failed());
        assert(snap.execution_dedup_reserved == 0U);
        for (const auto& child : snap.children) {
            assert(child.risk_reservation == Quantity{});
        }
    }

    if (!use_fram) {
        std::filesystem::remove(journal_path, ignored);
        std::filesystem::remove(journal_path.string() + ".lock", ignored);
        std::filesystem::remove(journal_path.string() + ".checkpoint", ignored);
    }
    return results;
}

void warm_cpu_frequency() {
    // Run ~80 ms of pure integer work before benchmark sampling so the first
    // 1,000-order RingFRAM stage (~60 ms total) measures steady-state CPU clocks
    // rather than OS idle P-state ramp-up.
    const auto start = std::chrono::steady_clock::now();
    volatile std::uint64_t acc = 0x9e3779b97f4a7c15ULL;
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds{80}) {
        std::uint64_t x = acc;
        for (int i = 0; i < 4096; ++i) {
            x ^= x >> 12U;
            x ^= x << 25U;
            x ^= x >> 27U;
            x *= 0x2545F4914F6CDD1DULL;
        }
        acc = x;
    }
}

void enforce_stage_targets(const std::array<StageMetrics, 2U>& stages, const bool use_fram) {
    if (use_fram) {
        // Issue #36 quantitative target: < 100 us flat O(1) RingFRAM commit
        // latency across both 1,000 and 4,000 retained orders.
        for (const auto& s : stages) {
            assert(s.submit_p50_us < 100.0);
            assert(s.fill_p50_us < 100.0 && s.fill_mean_us < 100.0);
            assert(s.cancel_p50_us < 100.0 && s.cancel_mean_us < 100.0);
        }
        assert(stages[1].submit_mean_us < 100.0);
    } else {
        // Issue #36 FileJournal target: flat O(1) OS physical flush floor
        // (independent of 4x retained history growth, vs 90-138 ms pre-#36).
        for (const auto& s : stages) {
            assert(s.submit_p50_us < 10'000.0);
            assert(s.fill_p50_us < 10'000.0);
            assert(s.cancel_p50_us < 10'000.0);
        }
        const auto& s1k = stages[0];
        const auto& s4k = stages[1];
        assert(s4k.submit_p50_us <= std::max(5'000.0, s1k.submit_p50_us * 2.25));
        assert(s4k.fill_p50_us <= std::max(5'000.0, s1k.fill_p50_us * 2.25));
        assert(s4k.cancel_p50_us <= std::max(5'000.0, s1k.cancel_p50_us * 2.25));
    }
}

}  // namespace

int main(const int argc, char** const argv) {
    bool run_fram = true;
    bool run_file = true;
    bool enforce_targets = false;
    std::string_view suffix{};
    for (int argi = 1; argi < argc; ++argi) {
        const std::string_view mode{argv[argi]};
        if (mode == "--fram-only") {
            run_file = false;
        } else if (mode == "--file-only") {
            run_fram = false;
            suffix = "-file-only";
        } else if (mode == "--enforce-targets") {
            enforce_targets = true;
        }
    }
    warm_cpu_frequency();
    std::printf("| Medium | Active Set | Retained Orders | Submit p50/p95/mean (us) | Fill p50/p95/mean (us) | Cancel p50/p95/mean (us) |\n");
    std::printf("| --- | ---: | ---: | ---: | ---: | ---: |\n");
    std::fflush(stdout);
    if (run_fram) {
        const auto fram_metrics = run_medium_benchmark(true, suffix);
        if (enforce_targets) {
            enforce_stage_targets(fram_metrics, true);
        }
    }
    if (run_file) {
        const auto file_metrics = run_medium_benchmark(false, suffix);
        if (enforce_targets) {
            enforce_stage_targets(file_metrics, false);
        }
    }
    return 0;
}
