#include "embedded_forwarder.hpp"
#include "sorx/runtime.hpp"
#include "persistence/transition_journal.hpp"
#include "persistence/state_delta.hpp"

#include "sorx/runtime_queues.hpp"
#include "sorx/dataplane/route_kernel.hpp"
#include "sorx/support/endian_io.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace sorx {
namespace {

VenueId effect_venue(const CoreEffect& effect) {
    return std::visit(
        [](const auto& item) { return item.intent.venue; },
        effect);
}

bool is_cancel_effect(const CoreEffect& effect) noexcept {
    return std::holds_alternative<DispatchCancelEffect>(effect);
}

struct QueuedWireId final {
    std::array<char, adapters::kMaximumWireOrderIdLength> bytes{};
    std::size_t length{};

    bool assign(std::string_view text) noexcept {
        if (text.empty() || text.size() > bytes.size()) return false;
        std::copy(text.begin(), text.end(), bytes.begin());
        length = text.size();
        return true;
    }

    [[nodiscard]] std::string_view view() const noexcept { return {bytes.data(), length}; }
};

// Symbols refer to the runtime's immutable startup dictionary. A polled
// envelope stays independent of the forwarding owner's next scratch output.
struct QueuedEffect final {
    adapters::DispatchAttemptKind kind{};
    VenueId venue{};
    ParentOrderId parent{};
    ChildOrderId child{};
    InstrumentId instrument{};
    Side side{};
    Quantity quantity{}, canonical_quantity{}, venue_quantity{};
    Price price{}, canonical_price{}, venue_price{};
    adapters::TimeInForce time_in_force{};
    std::uint64_t revision{}, session_epoch{}, attempt{};
    QueuedWireId wire_id, original_id;
    std::string_view symbol;

    bool assign(const CoreEffect& effect, const std::set<std::string, std::less<>>& symbols) {
        return std::visit([&](const auto& dispatch) {
            const auto& intent = dispatch.intent;
            const auto name = symbols.find(intent.wire_symbol);
            if (name == symbols.end()) return false;
            symbol = *name;
            venue = intent.venue;
            parent = intent.parent;
            child = intent.child;
            side = intent.side;
            session_epoch = intent.session_epoch;
            attempt = intent.dispatch_attempt_id;
            if constexpr (std::is_same_v<std::decay_t<decltype(dispatch)>, DispatchNewEffect>) {
                kind = adapters::DispatchAttemptKind::New;
                instrument = intent.instrument;
                quantity = intent.quantity;
                canonical_quantity = intent.canonical_quantity;
                venue_quantity = intent.venue_quantity;
                price = intent.limit_price;
                canonical_price = intent.canonical_limit_price;
                venue_price = intent.venue_limit_price;
                revision = intent.parent_revision;
                time_in_force = intent.time_in_force;
                return wire_id.assign(intent.wire_order_id);
            } else {
                kind = adapters::DispatchAttemptKind::Cancel;
                quantity = intent.original_quantity;
                canonical_quantity = intent.canonical_original_quantity;
                venue_quantity = intent.venue_original_quantity;
                return wire_id.assign(intent.cancel_wire_order_id) && original_id.assign(intent.original_wire_order_id);
            }
        }, effect);
    }

    void write_into(CoreEffect& output) const {
        if (kind == adapters::DispatchAttemptKind::Cancel) {
            auto& cancel = std::get<DispatchCancelEffect>(output).intent;
            cancel.venue = venue;
            cancel.parent = parent;
            cancel.child = child;
            cancel.side = side;
            cancel.original_quantity = quantity;
            cancel.session_epoch = session_epoch;
            cancel.original_wire_order_id.assign(original_id.view());
            cancel.cancel_wire_order_id.assign(wire_id.view());
            cancel.wire_symbol.assign(symbol);
            cancel.dispatch_attempt_id = attempt;
            cancel.canonical_original_quantity = canonical_quantity;
            cancel.venue_original_quantity = venue_quantity;
            return;
        }
        auto& send = std::get<DispatchNewEffect>(output).intent;
        send.venue = venue;
        send.parent = parent;
        send.child = child;
        send.instrument = instrument;
        send.side = side;
        send.quantity = quantity;
        send.limit_price = price;
        send.time_in_force = time_in_force;
        send.parent_revision = revision;
        send.session_epoch = session_epoch;
        send.wire_order_id.assign(wire_id.view());
        send.wire_symbol.assign(symbol);
        send.dispatch_attempt_id = attempt;
        send.canonical_quantity = canonical_quantity;
        send.canonical_limit_price = canonical_price;
        send.venue_quantity = venue_quantity;
        send.venue_limit_price = venue_price;
    }

    void start(DispatchStartedEvent& event) const {
        event.child = child;
        event.kind = kind;
        event.attempt_id = 0;
        event.venue = venue;
        event.session_epoch = session_epoch;
        event.wire_order_id.assign(wire_id.view());
    }
};

bool child_is_terminal(const ChildState state) noexcept {
    return state == ChildState::Filled ||
           state == ChildState::Canceled ||
           state == ChildState::Rejected;
}

inline constexpr persistence::RecordType runtime_state_record_type = 2'000U;
inline constexpr persistence::RecordType runtime_delta_record_type = 2'001U;
inline constexpr persistence::RecordType runtime_packed_base_record_type = 2'002U;
inline constexpr std::uint32_t runtime_state_magic = 0x53585253U;
inline constexpr std::uint16_t runtime_state_version = 3U;

void put_u8(std::vector<std::byte>& output, const std::uint8_t value) {
    output.push_back(static_cast<std::byte>(value));
}

void put_u16(std::vector<std::byte>& output, const std::uint16_t value) {
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xffU));
    output.push_back(static_cast<std::byte>(value & 0xffU));
}

void put_u32(std::vector<std::byte>& output, const std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

void put_u64(std::vector<std::byte>& output, const std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

class RuntimeStateReader final {
public:
    explicit RuntimeStateReader(const std::span<const std::byte> bytes)
        : bytes_(bytes) {}

    std::uint8_t u8() {
        require(1U);
        return std::to_integer<std::uint8_t>(bytes_[offset_++]);
    }

    std::uint16_t u16() {
        require(2U);
        std::uint16_t value = 0U;
        for (std::size_t index = 0U; index < 2U; ++index) {
            value = static_cast<std::uint16_t>(
                (value << 8U) |
                std::to_integer<std::uint16_t>(bytes_[offset_ + index]));
        }
        offset_ += 2U;
        return value;
    }

    std::uint32_t u32() {
        require(4U);
        std::uint32_t value = 0U;
        for (std::size_t index = 0U; index < 4U; ++index) {
            value = (value << 8U) |
                    std::to_integer<std::uint32_t>(bytes_[offset_ + index]);
        }
        offset_ += 4U;
        return value;
    }

    std::uint64_t u64() {
        require(8U);
        std::uint64_t value = 0U;
        for (std::size_t index = 0U; index < 8U; ++index) {
            value = (value << 8U) |
                    std::to_integer<std::uint64_t>(bytes_[offset_ + index]);
        }
        offset_ += 8U;
        return value;
    }

    std::vector<std::byte> bytes() {
        const std::uint32_t size = u32();
        require(size);
        std::vector<std::byte> output(
            bytes_.begin() + static_cast<std::ptrdiff_t>(offset_),
            bytes_.begin() + static_cast<std::ptrdiff_t>(offset_ + size));
        offset_ += size;
        return output;
    }

    void require_end() const {
        if (offset_ != bytes_.size()) {
            throw std::runtime_error("trailing bytes in runtime state image");
        }
    }

private:
    void require(const std::size_t size) const {
        if (size > bytes_.size() - offset_) {
            throw std::runtime_error("truncated runtime state image");
        }
    }

    std::span<const std::byte> bytes_;
    std::size_t offset_{};
};

struct SavedRuntimeState final {
    std::uint64_t rib_revision{};
    std::uint64_t candidate_generation{};
    std::map<VenueId, AdminState> venue_admin;
    std::vector<std::byte> core_state;
};

void write_runtime_state_prefix_into(
    const RouteRib& rib,
    const CandidateTable& candidates,
    std::vector<std::pair<VenueId, AdminState>>& venue_admin_scratch,
    std::vector<std::byte>& output) {
    venue_admin_scratch.clear();
    for (const auto& route : rib.routes()) {
        const auto found = std::lower_bound(
            venue_admin_scratch.begin(),
            venue_admin_scratch.end(),
            route.venue,
            [](const auto& entry, const VenueId id) {
                return entry.first < id;
            });
        if (found == venue_admin_scratch.end() || found->first != route.venue) {
            venue_admin_scratch.insert(found, {route.venue, route.admin_state});
        } else if (found->second != route.admin_state) {
            throw std::logic_error(
                "RIB venue has inconsistent administrative state");
        }
    }
    output.clear();
    put_u32(output, runtime_state_magic);
    put_u16(output, runtime_state_version);
    put_u64(output, rib.revision());
    put_u64(output, candidates.generation());
    put_u32(output, static_cast<std::uint32_t>(venue_admin_scratch.size()));
    for (const auto& [venue, state] : venue_admin_scratch) {
        put_u32(output, venue.value());
        put_u8(output, static_cast<std::uint8_t>(state));
    }
}

SavedRuntimeState decode_runtime_state(const std::span<const std::byte> bytes) {
    RuntimeStateReader reader(bytes);
    if (reader.u32() != runtime_state_magic ||
        reader.u16() != runtime_state_version) {
        throw persistence::IncompatibleJournal("incompatible runtime state image");
    }
    SavedRuntimeState output;
    output.rib_revision = reader.u64();
    output.candidate_generation = reader.u64();
    if (output.rib_revision == 0U || output.candidate_generation == 0U) {
        throw std::runtime_error("invalid restored RIB/FIB generation");
    }
    const std::uint32_t venue_count = reader.u32();
    for (std::uint32_t index = 0U; index < venue_count; ++index) {
        const VenueId venue{reader.u32()};
        const auto state = static_cast<AdminState>(reader.u8());
        if (!venue ||
            (state != AdminState::Up && state != AdminState::Down) ||
            !output.venue_admin.emplace(venue, state).second) {
            throw std::runtime_error(
                "invalid venue admin state in runtime image");
        }
    }
    output.core_state = reader.bytes();
    reader.require_end();
    return output;
}

persistence::JournalHeader journal_header_for(
    const config::ValidatedConfiguration& validated) {
    if (validated.schema_version == 0U || validated.account_id.empty() ||
        validated.ingress_capacity == 0U || validated.routes.empty() ||
        validated.venues.empty()) {
        throw std::invalid_argument(
            "runtime requires a complete validated configuration");
    }
    const config::Sha256Digest recomputed =
        config::compute_route_critical_hash(validated);
    const std::string recomputed_hex = config::sha256_hex(recomputed);
    if (validated.route_critical_hash != recomputed ||
        validated.route_critical_hash_hex != recomputed_hex) {
        throw std::invalid_argument(
            "validated configuration route-critical hash mismatch");
    }

    persistence::JournalHeader header;
    header.schema_version = validated.schema_version;
    header.account_context = validated.account_id;
    for (std::size_t index = 0U;
         index < header.route_critical_hash.size();
         ++index) {
        header.route_critical_hash[index] =
            static_cast<std::byte>(recomputed[index]);
    }
    return header;
}

adapters::WireProfileIdentity configured_wire_profile(
    const config::VenueConfiguration& venue) {
    return adapters::WireProfileIdentity{
        venue.id,
        venue.order_entry_profile_id,
        venue.order_entry_profile,
        venue.order_entry_session_identity,
        venue.dictionary_identity,
        venue.sender_comp_id,
        venue.target_comp_id,
    };
}

std::shared_ptr<const adapters::WireIdentityFactory>
validate_wire_identity_factory(
    const config::ValidatedConfiguration& validated,
    std::shared_ptr<const adapters::WireIdentityFactory> factory) {
    if (!factory) {
        throw std::invalid_argument(
            "runtime requires a wire identity factory");
    }

    std::map<VenueId, adapters::WireProfileIdentity> expected;
    for (const auto& venue : validated.venues) {
        const auto profile = configured_wire_profile(venue);
        if (!profile.venue || !profile.profile ||
            profile.profile_name.empty() ||
            profile.session_identity.empty() ||
            profile.dictionary_identity.empty() ||
            profile.sender_comp_id.empty() ||
            profile.target_comp_id.empty() ||
            !expected.emplace(profile.venue, profile).second) {
            throw std::invalid_argument(
                "invalid configured wire profile identity");
        }
    }

    std::map<VenueId, adapters::WireProfileIdentity> actual;
    for (const auto& profile : factory->profiles()) {
        if (!profile.venue || !profile.profile ||
            profile.profile_name.empty() ||
            profile.session_identity.empty() ||
            profile.dictionary_identity.empty() ||
            profile.sender_comp_id.empty() ||
            profile.target_comp_id.empty() ||
            !actual.emplace(profile.venue, profile).second) {
            throw std::invalid_argument(
                "invalid or duplicate factory wire profile identity");
        }
    }
    if (actual != expected) {
        throw std::invalid_argument(
            "wire identity factory does not match validated configuration");
    }
    return factory;
}

}  // namespace

struct SorRuntime::Impl final {
    using EgressQueue = runtime::PriorityEgressQueue<QueuedEffect>;
    struct CoordinatorWork {
        void (*run)(void*);
        void* context;
    };

    enum class AdmissionMode { WaitNormal, TryNormal, Critical };

    struct Processed final {
        CommandReceipt receipt;
        std::span<const ParentReport> reports;
        std::uint64_t dispatch_attempt_id{};
    };

    struct HeldNormalReservation final {
        EgressQueue* queue{};
        EgressQueue::NormalReservation reservation;
        std::size_t effect_index{};
    };

    struct QueuedParentReport final {
        static constexpr std::size_t kMaximumReasonBytes = 128U;
        ParentOrderId parent{};
        ParentReportKind kind{ParentReportKind::Accepted};
        ParentState state{ParentState::Routing};
        Quantity cumulative_filled{};
        Quantity explicit_remainder{};
        std::array<char, kMaximumReasonBytes> reason{};
        std::uint8_t reason_length{};

        void assign(const ParentReport& source) noexcept {
            parent = source.parent;
            kind = source.kind;
            state = source.state;
            cumulative_filled = source.cumulative_filled;
            explicit_remainder = source.explicit_remainder;
            const std::size_t copied =
                std::min(source.reason.size(), reason.size());
            std::copy(
                source.reason.begin(),
                source.reason.begin() + static_cast<std::ptrdiff_t>(copied),
                reason.begin());
            reason_length = static_cast<std::uint8_t>(copied);
        }

        void write_into(ParentReport& destination) const {
            destination.parent = parent;
            destination.kind = kind;
            destination.state = state;
            destination.cumulative_filled = cumulative_filled;
            destination.explicit_remainder = explicit_remainder;
            destination.reason.assign(reason.data(), reason_length);
        }
    };

    struct SinkChange final {
        IParentReportSink* sink{};
        std::shared_ptr<std::promise<void>> completed;
    };

    using ReportWork = std::variant<QueuedParentReport, SinkChange>;

    struct VenueIngress final {
        std::unique_ptr<runtime::CapacityGate> market_data;
        std::unique_ptr<runtime::CapacityGate> order_entry;
    };

    struct Admission final {
        runtime::CapacityGate* gate{};
        bool critical{};
        bool valid{true};
    };

    RouteRib rib;
    FibCompiler compiler;
    CoreConfiguration core_configuration;
    std::vector<config::InstrumentConfiguration> configured_instruments;
    std::vector<config::VenueConfiguration> configured_venues;
    std::function<void()> coordinator_thread_start;
    std::shared_ptr<const adapters::WireIdentityFactory>
        wire_identity_factory;
    std::shared_ptr<const CandidateTable> candidates;
    std::unique_ptr<detail::EmbeddedForwarder> core;
    std::filesystem::path checkpoint_path;
    std::optional<persistence::CheckpointWriter> checkpoint_writer;
    std::size_t checkpoint_interval_batches{};
    std::size_t batches_since_checkpoint{};
    std::uint64_t last_committed_record_id{};
    std::uint64_t last_committed_batch_id{};
    std::vector<std::byte> committed_image;
    std::vector<std::byte> state_image;
    persistence::IncrementalStateTracker state_tracker;
    std::vector<std::byte> active_head_scratch;
    std::vector<std::byte> slot_scratch;
    std::vector<std::byte> delta_bytes;
    std::vector<std::byte> packed_base;
    bool has_durable_base{};
    bool pending_post_recovery_parent_sync{};
    std::size_t pending_normal_dispatches{};
    std::size_t dispatch_slots_per_child{};
    std::vector<std::byte> image_prefix;
    std::vector<std::pair<VenueId, AdminState>> venue_admin_scratch;
    std::uint64_t image_fib_generation{};
    std::map<VenueId, std::size_t> cancel_counts;
    persistence::TransitionJournal journal;
    std::map<VenueId, std::unique_ptr<EgressQueue>> egress;
    std::set<std::string, std::less<>> wire_symbols;
    std::array<QueuedEffect, dataplane::kMaximumCandidatesPerInstrument + 1> prepared_egress;
    CoreEvent dispatch_start{0, DispatchStartedEvent{}};
    std::map<VenueId, VenueIngress> venue_ingress;
    std::unique_ptr<runtime::BoundedPriorityIngressQueue<CoordinatorWork>>
        coordinator_queue;
    std::unique_ptr<runtime::BoundedQueue<ReportWork>> report_queue;
    std::thread coordinator_thread;
    std::thread report_thread;
    std::thread::id coordinator_thread_id;
    std::atomic<bool> accepting{true};
    std::atomic<bool> report_sink_active{false};
    std::atomic<std::uint64_t> report_callback_failure_count{};
    std::uint64_t next_ingress_sequence{1U};
    std::set<ChildOrderId> recovery_unreconciled;
    bool recovery_is_pending{true};
    bool fail_stopped{};

    Impl(
        RuntimeConfiguration configuration,
        std::shared_ptr<const adapters::WireIdentityFactory>
            input_wire_identity_factory,
        std::unique_ptr<recorder::ICommitLog> transition_log)
        : core_configuration(configuration.validated.core),
          configured_instruments(configuration.validated.instruments),
          configured_venues(configuration.validated.venues),
          coordinator_thread_start(
              std::move(configuration.on_coordinator_thread_start)),
          wire_identity_factory(validate_wire_identity_factory(
              configuration.validated,
              std::move(input_wire_identity_factory))),
          checkpoint_path(
              configuration.checkpoint_path.empty() && !transition_log
                  ? std::filesystem::path{
                        configuration.journal_path.string() + ".checkpoint"}
                  : std::move(configuration.checkpoint_path)),
          checkpoint_interval_batches(configuration.checkpoint_interval_batches),
          journal(
              std::move(configuration.journal_path),
              journal_header_for(configuration.validated), std::move(transition_log)),
          coordinator_queue(std::make_unique<
              runtime::BoundedPriorityIngressQueue<CoordinatorWork>>(
                  configuration.validated.ingress_capacity,
                  std::max<std::size_t>(
                      1U, configuration.validated.venues.size()))),
          report_queue(std::make_unique<runtime::BoundedQueue<ReportWork>>(
              configuration.validated.ingress_capacity)) {
        if (!checkpoint_path.empty()) checkpoint_writer.emplace(checkpoint_path, journal.header());
        if (checkpoint_interval_batches == 0U) {
            throw std::invalid_argument("checkpoint interval must be positive");
        }

        for (const auto& venue : configuration.validated.venues) {
            if (!venue.id || venue.market_data_ingress_capacity == 0U ||
                venue.order_entry_ingress_capacity == 0U ||
                venue.cancel_egress_capacity == 0U ||
                venue.normal_egress_capacity == 0U ||
                egress.contains(venue.id)) {
                throw std::invalid_argument(
                    "invalid or duplicate venue runtime configuration");
            }
            egress.emplace(
                venue.id,
                std::make_unique<EgressQueue>(
                    venue.cancel_egress_capacity,
                    venue.normal_egress_capacity));
            VenueIngress ingress;
            ingress.market_data = std::make_unique<runtime::CapacityGate>(
                venue.market_data_ingress_capacity);
            ingress.order_entry = std::make_unique<runtime::CapacityGate>(
                venue.order_entry_ingress_capacity);
            venue_ingress.emplace(venue.id, std::move(ingress));
        }
        for (const auto& route : configuration.validated.routes) {
            wire_symbols.insert(route.wire_symbol);
            if (!egress.contains(route.venue)) {
                throw std::invalid_argument(
                    "configured route has no VenueRuntime");
            }
        }

        std::get<DispatchStartedEvent>(dispatch_start.payload).wire_order_id.reserve(
            adapters::kMaximumWireOrderIdLength);
        const auto replay = journal.replay();
        std::uint64_t restored_record_id = 0U;
        std::optional<SavedRuntimeState> restored;
        persistence::SegmentedRuntimeImage recovery_image;
        const auto checkpoint = checkpoint_path.empty() ? std::nullopt :
            persistence::CheckpointStore::read(checkpoint_path, journal.header());
        if (checkpoint.has_value()) {
            if (checkpoint->last_record_id > replay.last_record_id ||
                checkpoint->last_batch_id > replay.last_batch_id) {
                throw persistence::IncompatibleJournal(
                    "checkpoint is ahead of the journal");
            }
            const auto status = recovery_image.load_raw_sxrs(
                checkpoint->payload, runtime_state_version);
            if (status == persistence::BaseLoadStatus::IncompatibleVersion) {
                throw persistence::IncompatibleJournal("incompatible runtime state image");
            }
            if (status != persistence::BaseLoadStatus::Ok) {
                throw persistence::JournalCorruption("invalid runtime checkpoint payload");
            }
            restored_record_id = checkpoint->last_record_id;
        }
        for (const auto& record : replay.records) {
            if (record.record_id <= restored_record_id) continue;
            if (record.type != runtime_state_record_type && record.type != runtime_delta_record_type &&
                record.type != runtime_packed_base_record_type) continue;
            if (record.version != runtime_state_version)
                throw persistence::IncompatibleJournal("unsupported runtime state version");
            if (record.type == runtime_state_record_type) {
                const auto status = recovery_image.load_raw_sxrs(
                    record.payload, runtime_state_version);
                if (status == persistence::BaseLoadStatus::IncompatibleVersion)
                    throw persistence::IncompatibleJournal("incompatible runtime state image");
                if (status != persistence::BaseLoadStatus::Ok)
                    throw persistence::JournalCorruption("invalid runtime recovery base");
            } else if (record.type == runtime_packed_base_record_type) {
                const auto status = recovery_image.load_packed_base(
                    record.payload, runtime_state_version);
                if (status == persistence::BaseLoadStatus::IncompatibleVersion)
                    throw persistence::IncompatibleJournal("incompatible runtime state image");
                if (status != persistence::BaseLoadStatus::Ok)
                    throw persistence::JournalCorruption("invalid packed runtime recovery base");
            } else if (recovery_image.empty() ||
                       !recovery_image.apply_delta(record.payload, runtime_state_version)) {
                throw persistence::JournalCorruption("runtime delta does not match the preceding recovery image");
            }
            restored_record_id = record.record_id;
        }
        if (!recovery_image.empty()) {
            if (!recovery_image.materialize_sxrs(committed_image)) {
                throw persistence::JournalCorruption("could not materialize runtime recovery image");
            }
            restored = decode_runtime_state(committed_image);
            has_durable_base = true;
        }
        if (restored_record_id != replay.last_record_id || (!restored && !replay.records.empty()))
            throw persistence::IncompatibleJournal("journal has no complete final runtime state");
        last_committed_record_id = replay.last_record_id;
        last_committed_batch_id = replay.last_batch_id;

        auto routes = std::move(configuration.validated.routes);
        report_thread = std::thread([this] { report_loop(); });
        coordinator_thread = std::thread([this] { coordinator_loop(); });
        try {
            invoke_wait(
                [this,
                 routes = std::move(routes),
                 restored = std::move(restored)]() mutable {
                    initialize_on_coordinator(
                        std::move(routes), std::move(restored));
                },
                true);
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~Impl() {
        shutdown();
    }

    void require_coordinator() const {
        if (std::this_thread::get_id() != coordinator_thread_id) {
            throw std::logic_error(
                "forwarding state accessed outside its coordinator");
        }
    }

    void coordinator_loop() noexcept {
        coordinator_thread_id = std::this_thread::get_id();
        if (coordinator_thread_start) {
            try {
                coordinator_thread_start();
            } catch (...) {
            }
        }
        while (auto work = coordinator_queue->wait_pop()) {
            work->run(work->context);
        }
    }

    void report_loop() noexcept {
        IParentReportSink* sink = nullptr;
        ParentReport delivered;
        delivered.reason.reserve(QueuedParentReport::kMaximumReasonBytes);
        while (auto work = report_queue->wait_pop()) {
            std::visit(
                [this, &sink, &delivered](auto& item) {
                    using T = std::decay_t<decltype(item)>;
                    if constexpr (std::is_same_v<T, SinkChange>) {
                        sink = item.sink;
                        report_sink_active.store(sink != nullptr, std::memory_order_release);
                        item.completed->set_value();
                    } else if (sink) {
                        try {
                            item.write_into(delivered);
                            sink->on_parent_report(delivered);
                        } catch (...) {
                            report_callback_failure_count.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                },
                *work);
        }
    }

    void shutdown() noexcept {
        if (!accepting.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        for (auto& [venue, ingress] : venue_ingress) {
            static_cast<void>(venue);
            ingress.market_data->close();
            ingress.order_entry->close();
        }
        coordinator_queue->close();
        if (coordinator_thread.joinable()) {
            coordinator_thread.join();
        }
        report_queue->close();
        if (report_thread.joinable()) {
            report_thread.join();
        }
    }

    // Public entry points are synchronous. Each caller lends its command,
    // reply and completion signal until the coordinator releases the mutex.
    template<class Function>
    auto invoke(Function& operation, AdmissionMode mode) {
        using Value = std::invoke_result_t<Function&>;
        using Reply = std::conditional_t<std::is_void_v<Value>, std::monostate, Value>;
        std::optional<Reply> reply;
        std::exception_ptr error;
        std::mutex mutex;
        std::condition_variable completion;
        bool done{};
        auto execute = [&] {
            try {
                if constexpr (std::is_void_v<Value>) {
                    operation();
                    reply.emplace();
                } else {
                    reply.emplace(operation());
                }
            } catch (...) {
                error = std::current_exception();
            }
            std::lock_guard lock(mutex);
            done = true;
            completion.notify_one();
        };
        CoordinatorWork work{[](void* context) { (*static_cast<decltype(execute)*>(context))(); }, &execute};
        bool queued;
        if (mode == AdmissionMode::Critical) queued = coordinator_queue->wait_push_critical(work);
        else if (mode == AdmissionMode::WaitNormal) queued = coordinator_queue->wait_push_normal(work);
        else queued = accepting.load(std::memory_order_acquire) && coordinator_queue->try_push_normal(work);
        if (!queued) return reply;
        std::unique_lock lock(mutex);
        completion.wait(lock, [&] { return done; });
        if (error) std::rethrow_exception(error);
        return reply;
    }

    template<class Function>
    auto invoke_wait(Function operation, bool critical = false) -> std::invoke_result_t<Function> {
        auto result = invoke(operation, critical ? AdmissionMode::Critical : AdmissionMode::WaitNormal);
        if (!result) throw std::runtime_error("runtime coordinator is stopped");
        if constexpr (!std::is_void_v<std::invoke_result_t<Function>>) return std::move(*result);
    }

    template<class Function>
    auto invoke_try(Function operation) {
        return invoke(operation, AdmissionMode::TryNormal);
    }

    void reserve_persistence_buffers() {
        require_coordinator();
        if (state_tracker.initialized()) return;
        const std::size_t prefix_bound = 64U + egress.size() * 5U;
        const std::size_t maximum = core->maximum_saved_state_size() + prefix_bound;
        const std::size_t active_head_max = core->maximum_active_head_size() + prefix_bound;
        const auto& rk = core->route_kernel();

        persistence::IncrementalCapacities inc_caps{};
        inc_caps.max_head_bytes = active_head_max;
        inc_caps.parent_slot_capacity = rk.parent_slot_capacity();
        inc_caps.archived_child_capacity = core_configuration.capacities.archived_children;
        inc_caps.completed_parent_capacity = core_configuration.capacities.completed_parents;
        inc_caps.logical_execution_capacity = core_configuration.capacities.executions;
        inc_caps.execution_table_capacity = rk.execution_table_slot_capacity();
        inc_caps.max_account_risk_bytes = 64U;
        state_tracker.reserve(inc_caps);

        compiler.reserve_standby(rib);
        image_prefix.reserve(prefix_bound);
        venue_admin_scratch.reserve(egress.size());
        active_head_scratch.reserve(active_head_max + 128U);
        slot_scratch.reserve(persistence::IncrementalStateTracker::kMaxRawParentSlotBytes + 128U);
        committed_image.reserve(maximum);
        state_image.reserve(maximum);
        // A single batch delta is O(delta); reserve ample bounded scratch for even a
        // full post-recovery parent sync or multi-child replacement step.
        const std::size_t delta_cap = std::min<std::size_t>(
            maximum,
            active_head_max +
                rk.parent_slot_capacity() * persistence::IncrementalStateTracker::kMaxFramedParentSlotBytes +
                65536U);
        delta_bytes.reserve(std::max<std::size_t>(delta_cap, 65536U));
        if (journal.bounded()) {
            packed_base.reserve(maximum + 4096U);
        }
        for (const auto& [venue, _] : egress) cancel_counts.emplace(venue, 0);
        // New dispatch changes only scalar fields in the current child, owner counters
        // and up to three credits per venue. Each scalar can straddle two words.
        // Its audit input contains fixed fields and the child's bounded wire ID.
        const auto changed_words = 2 * (18 + 3 * egress.size());
        const auto payload_bytes = 72 + adapters::kMaximumWireOrderIdLength + 20 + 12 * changed_words;
        dispatch_slots_per_child = persistence::TransitionJournal::slots_for_payload(2, payload_bytes);
    }

    void initialize_on_coordinator(
        std::vector<RouteConfig> routes,
        std::optional<SavedRuntimeState> restored) {
        require_coordinator();
        std::vector<RouteValidationError> errors;
        if (!rib.replace_all(std::move(routes), errors)) {
            throw std::invalid_argument("runtime RouteRib validation failed");
        }

        if (restored.has_value()) {
            for (const auto& [venue, state] : restored->venue_admin) {
                if (!rib.set_admin(venue, state)) {
                    throw persistence::IncompatibleJournal(
                        "restored venue is absent from current RIB");
                }
            }
            if (!rib.restore_revision(restored->rib_revision)) {
                throw persistence::IncompatibleJournal(
                    "restored RIB revision is invalid");
            }
            candidates = compiler.compile_at_generation(
                rib, restored->candidate_generation);
            core = std::make_unique<detail::EmbeddedForwarder>(
                core_configuration,
                candidates,
                wire_identity_factory);
            core->restore_state(restored->core_state);
            reserve_persistence_buffers();
            if (!state_tracker.seed_from_sxrs(committed_image, runtime_state_version)) {
                throw persistence::JournalCorruption(
                    "could not initialize incremental state tracker from recovered image");
            }
            committed_image.clear();
            next_ingress_sequence =
                core->snapshot().last_ingress_sequence + 1U;
            core->begin_recovery();
            pending_post_recovery_parent_sync = true;

            const SorSnapshot restored_snapshot = core->snapshot();
            for (const auto& child : restored_snapshot.children) {
                if (child_is_terminal(child.state)) {
                    continue;
                }
                recovery_unreconciled.insert(child.id);
                if (child.active_dispatch_attempt.has_value() ||
                    child.state == ChildState::DispatchStarted ||
                    child.state == ChildState::PendingAcknowledgement) {
                    const Processed uncertain = process_on_coordinator(
                        DispatchTimeoutEvent{
                            child.id,
                            "recovered dispatch without a definitive venue outcome",
                        },
                        false);
                    if (!uncertain.receipt.accepted()) {
                        throw persistence::IncompatibleJournal(
                            "could not suspend uncertain recovered child");
                    }
                }
            }
        } else {
            candidates = compiler.compile(rib);
            core = std::make_unique<detail::EmbeddedForwarder>(
                core_configuration,
                candidates,
                wire_identity_factory);
            reserve_persistence_buffers();
            core->begin_recovery();
        }

        const Processed gate =
            process_on_coordinator(RoutingGateEvent{false}, false);
        if (!gate.receipt.accepted()) {
            throw persistence::JournalIoError(
                "could not persist startup routing gate");
        }
    }

    bool reopen_committed_bytes(
        std::shared_ptr<const CandidateTable> fallback_candidates,
        const std::uint64_t fallback_sequence) noexcept {
        require_coordinator();
        try {
            state_tracker.discard_stage();
            const auto replay = journal.replay();
            std::uint64_t restored_record_id = 0U;
            persistence::SegmentedRuntimeImage recovery_image;
            const auto checkpoint = checkpoint_path.empty() ? std::nullopt :
                persistence::CheckpointStore::read(checkpoint_path, journal.header());
            if (checkpoint.has_value() &&
                checkpoint->last_record_id <= replay.last_record_id &&
                checkpoint->last_batch_id <= replay.last_batch_id) {
                if (recovery_image.load_raw_sxrs(
                        checkpoint->payload, runtime_state_version) !=
                    persistence::BaseLoadStatus::Ok) {
                    return false;
                }
                restored_record_id = checkpoint->last_record_id;
            }
            for (const auto& record : replay.records) {
                if (record.record_id <= restored_record_id) continue;
                if (record.type != runtime_state_record_type &&
                    record.type != runtime_delta_record_type &&
                    record.type != runtime_packed_base_record_type) continue;
                if (record.version != runtime_state_version) return false;
                if (record.type == runtime_state_record_type) {
                    if (recovery_image.load_raw_sxrs(
                            record.payload, runtime_state_version) !=
                        persistence::BaseLoadStatus::Ok) {
                        return false;
                    }
                } else if (record.type == runtime_packed_base_record_type) {
                    if (recovery_image.load_packed_base(
                            record.payload, runtime_state_version) !=
                        persistence::BaseLoadStatus::Ok) {
                        return false;
                    }
                } else if (recovery_image.empty() ||
                           !recovery_image.apply_delta(record.payload, runtime_state_version)) {
                    return false;
                }
                restored_record_id = record.record_id;
            }
            if (recovery_image.empty()) {
                if (!replay.records.empty()) return false;
                candidates = std::move(fallback_candidates);
                image_fib_generation = 0U;
                core = std::make_unique<detail::EmbeddedForwarder>(
                    core_configuration, candidates, wire_identity_factory);
                core->begin_recovery();
                committed_image.clear();
                has_durable_base = false;
                pending_post_recovery_parent_sync = false;
                next_ingress_sequence = fallback_sequence;
                return true;
            }
            if (restored_record_id != replay.last_record_id) return false;
            committed_image.clear();
            if (!recovery_image.materialize_sxrs(committed_image)) return false;
            const SavedRuntimeState saved = decode_runtime_state(committed_image);
            for (const auto& [venue, state] : saved.venue_admin) {
                if (!rib.set_admin(venue, state)) return false;
            }
            if (!rib.restore_revision(saved.rib_revision)) return false;
            candidates = compiler.compile_at_generation(rib, saved.candidate_generation);
            image_fib_generation = 0U;
            const bool was_recovering = recovery_is_pending;
            core = std::make_unique<detail::EmbeddedForwarder>(
                core_configuration, candidates, wire_identity_factory);
            core->restore_state(saved.core_state);
            if (was_recovering && core->snapshot().routing_enabled == false) {
                // Keep recovery state consistent with durable image.
            }
            if (!state_tracker.seed_from_sxrs(committed_image, runtime_state_version)) return false;
            committed_image.clear();
            has_durable_base = true;
            pending_post_recovery_parent_sync = false;
            next_ingress_sequence = core->snapshot().last_ingress_sequence + 1U;
            return true;
        } catch (...) {
            return false;
        }
    }

    void rollback_core(
        std::shared_ptr<const CandidateTable> previous_candidates,
        const std::uint64_t sequence) noexcept {
        require_coordinator();
        state_tracker.discard_stage();
        candidates = std::move(previous_candidates);
        if (!candidates || image_fib_generation != candidates->generation()) {
            image_fib_generation = 0U;
        }
        core->rollback_transition();
        next_ingress_sequence = sequence;
    }

    void publish_credits() {
        for (const auto& [venue, queue] : egress) {
            auto [normal, cancel] = queue->available_credits();
            constexpr auto maximum = std::numeric_limits<std::uint32_t>::max();
            core->set_egress_credits(venue, static_cast<std::uint32_t>(std::min<std::size_t>(normal, maximum)),
                static_cast<std::uint32_t>(std::min<std::size_t>(cancel, maximum)));
        }
    }

    [[nodiscard]] std::uint64_t sample_observation_time_ns() const noexcept {
        require_coordinator();
        const auto raw = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const std::uint64_t sample = raw <= 0 ? 1U : static_cast<std::uint64_t>(raw);
        return std::max<std::uint64_t>(
            1U, std::max(sample, core->last_observation_time_ns()));
    }

    Processed process_on_coordinator(
        CoreEventPayload payload,
        const bool public_command,
        const std::uint64_t observation_time_ns = 0U) {
        CoreEvent event{0U, std::move(payload), observation_time_ns};
        return process_event_on_coordinator(event, public_command);
    }

    Processed process_event_on_coordinator(CoreEvent& event, bool public_command) {
        const auto& payload = event.payload;
        require_coordinator();
        Processed processed;
        if (fail_stopped) {
            processed.receipt.error = CommandError::JournalFailure;
            return processed;
        }
        if (public_command && recovery_is_pending &&
            !std::holds_alternative<ParentCancelEvent>(payload)) {
            processed.receipt.error = CommandError::RecoveryInProgress;
            return processed;
        }

        const std::uint64_t sequence = next_ingress_sequence++;
        reserve_persistence_buffers();
        core->begin_transition();
        publish_credits();
        const auto previous_candidates = candidates;
        const auto rollback = [&] { rollback_core(previous_candidates, sequence); };
        auto lane = recorder::DurabilityLane::Normal;
        const auto* started = std::get_if<DispatchStartedEvent>(&payload);
        const auto* dispatched = std::get_if<LocalDispatchEvent>(&payload);
        if (std::holds_alternative<ParentCancelEvent>(payload) ||
            std::holds_alternative<KillSwitchEvent>(payload) ||
            (started && started->kind == adapters::DispatchAttemptKind::Cancel) ||
            (dispatched && dispatched->result.kind == adapters::DispatchAttemptKind::Cancel)) {
            lane = recorder::DurabilityLane::Cancel;
        } else if (dispatched || std::holds_alternative<ExecutionReportEvent>(payload) ||
                   std::holds_alternative<ReconciliationEvent>(payload) ||
                   std::holds_alternative<DispatchTimeoutEvent>(payload) ||
                   std::holds_alternative<RoutingGateEvent>(payload)) {
            lane = recorder::DurabilityLane::Reconciliation;
        }
        event.ingress_sequence = sequence;
        if (event.observation_time_ns == 0U) {
            event.observation_time_ns = sample_observation_time_ns();
        }

        std::array<HeldNormalReservation, dataplane::kMaximumCandidatesPerInstrument> reservations;
        std::size_t normal_count{};
        detail::AppliedTransaction applied;
        persistence::BatchCommit commit;
        bool append_attempted = false;
        try {
            if (const auto* published =
                    std::get_if<CandidateTablePublishedEvent>(&payload);
                published != nullptr && published->table) {
                candidates = published->table;
            }
            const auto growth_before = journal.bounded() ? core->completion_image_growth_bound() : 0;
            applied = core->apply_borrowed(event);
            processed.receipt.ingress_sequence = sequence;
            processed.receipt.error = applied.command_error;
            processed.receipt.idempotent_replay = applied.idempotent_replay;
            if (!applied.command_accepted) {
                if (applied.rejected_before_mutation) {
                    core->commit_transition();
                    next_ingress_sequence = sequence;
                } else {
                    rollback();
                }
                if (fail_stopped) processed.receipt.error = CommandError::JournalFailure;
                processed.receipt.ingress_sequence = 0U;
                return processed;
            }

            for (std::size_t index = 0U; index < applied.effects.size(); ++index) {
                const CoreEffect& effect = applied.effects[index];
                if (index >= prepared_egress.size() || !prepared_egress[index].assign(effect, wire_symbols)) {
                    rollback();
                    fail_stopped = true;
                    processed.receipt.ingress_sequence = 0U;
                    processed.receipt.error = CommandError::JournalFailure;
                    return processed;
                }
                if (is_cancel_effect(effect)) {
                    continue;
                }
                const VenueId venue = effect_venue(effect);
                const auto queue = egress.find(venue);
                if (queue == egress.end()) {
                    rollback();
                    fail_stopped = true;
                    processed.receipt.ingress_sequence = 0U;
                    processed.receipt.error = CommandError::JournalFailure;
                    return processed;
                }
                auto reservation = queue->second->try_reserve_normal();
                if (!reservation.has_value()) {
                    rollback();
                    processed.receipt.ingress_sequence = 0U;
                    processed.receipt.error = fail_stopped
                        ? CommandError::JournalFailure
                        : CommandError::IngressSaturated;
                    return processed;
                }
                reservations.at(normal_count++) = HeldNormalReservation{
                    queue->second.get(), std::move(*reservation), index};
            }

            for (auto& [_, count] : cancel_counts) count = 0;
            for (const auto& effect : applied.effects) {
                if (!is_cancel_effect(effect)) {
                    continue;
                }
                const VenueId venue = effect_venue(effect);
                const auto queue = egress.find(venue);
                if (queue == egress.end()) {
                    rollback();
                    fail_stopped = true;
                    processed.receipt.ingress_sequence = 0U;
                    processed.receipt.error = CommandError::JournalFailure;
                    return processed;
                }
                ++cancel_counts.at(venue);
            }
            for (const auto& [venue, required] : cancel_counts) {
                if (required && !egress.at(venue)->cancel_has_capacity(required)) {
                    rollback();
                    processed.receipt.ingress_sequence = 0U;
                    processed.receipt.error = fail_stopped
                        ? CommandError::JournalFailure
                        : CommandError::IngressSaturated;
                    return processed;
                }
            }

            if (image_fib_generation != candidates->generation()) {
                write_runtime_state_prefix_into(
                    rib, *candidates, venue_admin_scratch, image_prefix);
                image_fib_generation = candidates->generation();
            }
            active_head_scratch.clear();
            core->save_active_head_into(active_head_scratch);
            const auto& rk = core->route_kernel();
            state_tracker.begin_stage(
                image_prefix,
                active_head_scratch,
                static_cast<std::uint32_t>(rk.transition_archived_base()),
                static_cast<std::uint32_t>(rk.transition_completed_base()));

            if (pending_post_recovery_parent_sync) {
                for (std::size_t slot = 0U; slot < rk.parent_slot_capacity(); ++slot) {
                    slot_scratch.clear();
                    rk.save_parent_slot_into(slot, slot_scratch);
                    if (!state_tracker.stage_parent_slot(slot, slot_scratch)) {
                        throw std::length_error("parent slot exceeds reserved incremental storage");
                    }
                }
            } else {
                for (const std::size_t slot : rk.dirty_parent_slots()) {
                    slot_scratch.clear();
                    rk.save_parent_slot_into(slot, slot_scratch);
                    if (!state_tracker.stage_parent_slot(slot, slot_scratch)) {
                        throw std::length_error("dirty parent slot exceeds reserved incremental storage");
                    }
                }
            }
            for (std::size_t i = rk.transition_archived_base(); i < rk.archived_child_count(); ++i) {
                slot_scratch.clear();
                rk.save_archived_range_into(i, i + 1U, slot_scratch);
                if (!state_tracker.stage_archived_child(slot_scratch)) {
                    throw std::length_error("archived child exceeds reserved incremental storage");
                }
            }
            for (std::size_t i = rk.transition_completed_base(); i < rk.completed_parent_count(); ++i) {
                slot_scratch.clear();
                rk.save_completed_range_into(i, i + 1U, slot_scratch);
                if (!state_tracker.stage_completed_parent(slot_scratch)) {
                    throw std::length_error("completed parent exceeds reserved incremental storage");
                }
            }
            for (const std::size_t slot : rk.dirty_execution_slots()) {
                slot_scratch.clear();
                rk.save_execution_slot_into(slot, slot_scratch);
                if (!state_tracker.stage_execution_slot(slot, slot_scratch)) {
                    throw std::length_error("execution slot exceeds reserved incremental storage");
                }
            }
            if (!has_durable_base) {
                slot_scratch.clear();
                rk.save_account_risk_into(slot_scratch);
                if (!state_tracker.stage_account_risk(slot_scratch)) {
                    throw std::length_error("account risk exceeds reserved incremental storage");
                }
            }

            const bool starts_new = started && started->kind == adapters::DispatchAttemptKind::New;
            if (!state_tracker.finalize_stage(starts_new, delta_bytes)) {
                throw std::length_error("incremental runtime delta exceeds reserved storage");
            }
            const bool encoded = has_durable_base && !delta_bytes.empty();

            std::array<persistence::RecordView, 4 * dataplane::kMaximumCandidatesPerInstrument + 16> records{};
            std::size_t audit_count{};
            for (const auto& record : applied.records)
                records.at(audit_count++) = {static_cast<persistence::RecordType>(record.kind),
                                             kDeterministicRecordVersion,
                                             record.ingress_sequence, record.payload};
            const auto audit_span = std::span{records}.first(audit_count);
            auto delta_records = records;
            delta_records.at(audit_count) = {
                runtime_delta_record_type, runtime_state_version, sequence, delta_bytes};
            const auto delta = std::span{delta_records}.first(audit_count + 1U);

            const std::size_t projected_base_bytes = journal.bounded()
                ? state_tracker.projected_packed_base_bytes()
                : state_tracker.projected_raw_sxrs_bytes();
            if (starts_new && !pending_normal_dispatches)
                throw std::logic_error("new dispatch has no authorization credit");
            const auto pending = pending_normal_dispatches - static_cast<std::size_t>(starts_new) + normal_count;
            if (pending > SIZE_MAX / dispatch_slots_per_child)
                throw persistence::TransitionCapacityExceeded("normal dispatch hold exceeds journal capacity");
            const auto held = pending * dispatch_slots_per_child;
            const auto prior_held = pending_normal_dispatches * dispatch_slots_per_child;
            const auto growth = journal.bounded() ? core->completion_image_growth_bound() : 0;
            std::size_t lifecycle = growth;
            if (growth) {
                const auto max_audit = core_configuration.capacities.audit_payload_bytes +
                    160 + 232 * core_configuration.maximum_aggressive_venues;
                std::size_t audit_bytes{};
                for (const auto& record : audit_span) audit_bytes += 16 + record.payload.size();
                const auto extra = max_audit - std::min(max_audit, audit_bytes);
                lifecycle = growth > UINT32_MAX - extra ? UINT32_MAX : growth + extra;
            }
            const bool admits_history = std::holds_alternative<ParentSubmitEvent>(payload) ||
                std::holds_alternative<ParentReplaceEvent>(payload) ||
                normal_count != 0U ||
                (growth && lane == recorder::DurabilityLane::Normal && !starts_new) ||
                (growth && growth >= growth_before && std::holds_alternative<ExecutionReportEvent>(payload));
            const bool admission_fits = !journal.bounded() || !admits_history ||
                journal.can_admit_new_with_base_bytes(
                    audit_span, projected_base_bytes, held, lifecycle, prior_held);
            bool use_base = !encoded || delta_bytes.size() >= projected_base_bytes ||
                            journal.should_refresh_base_with_base_bytes(
                                audit_span, projected_base_bytes, delta, lane, held, prior_held, lifecycle);
            if (starts_new && encoded &&
                !journal.can_append_with_base_bytes(
                    audit_span, projected_base_bytes, lane, held, true, prior_held)) {
                use_base = false;
            }
            const bool can_commit = use_base
                ? journal.can_append_with_base_bytes(
                      audit_span, projected_base_bytes, lane, held, true, prior_held)
                : journal.can_append(delta, lane, held, false, prior_held);
            if (!admission_fits || !can_commit) {
                rollback();
                processed.receipt.ingress_sequence = 0;
                processed.receipt.error = fail_stopped
                    ? CommandError::JournalFailure
                    : CommandError::IngressSaturated;
                return processed;
            }
            std::span<const persistence::RecordView> chosen = delta;
            if (use_base) {
                if (journal.bounded()) {
                    if (!state_tracker.materialize_projected_packed_base(packed_base)) {
                        throw std::length_error("packed runtime recovery base exceeds reserved storage");
                    }
                    records.at(audit_count) = {
                        runtime_packed_base_record_type, runtime_state_version, sequence, packed_base};
                } else {
                    if (!state_tracker.materialize_projected_sxrs(state_image)) {
                        throw std::length_error("runtime recovery base exceeds reserved storage");
                    }
                    records.at(audit_count) = {
                        runtime_state_record_type, runtime_state_version, sequence, state_image};
                }
                chosen = std::span{records}.first(audit_count + 1U);
            }
            append_attempted = true;
            commit = journal.append_batch(chosen, lane, use_base);
            state_tracker.commit_stage();
            core->commit_transition();
            has_durable_base = true;
            pending_post_recovery_parent_sync = false;
            pending_normal_dispatches = pending;
        } catch (const persistence::TransitionCapacityExceeded&) {
            if (append_attempted) {
                if (!reopen_committed_bytes(previous_candidates, sequence) ||
                    next_ingress_sequence != sequence) {
                    fail_stopped = true;
                }
            } else {
                rollback();
            }
            processed.receipt.ingress_sequence = 0U;
            processed.receipt.error = fail_stopped
                ? CommandError::JournalFailure
                : CommandError::IngressSaturated;
            return processed;
        } catch (const std::exception&) {
            if (append_attempted) {
                static_cast<void>(reopen_committed_bytes(previous_candidates, sequence));
            } else {
                rollback();
            }
            fail_stopped = true;
            processed.receipt.ingress_sequence = 0U;
            processed.receipt.error = CommandError::JournalFailure;
            return processed;
        } catch (...) {
            if (append_attempted) {
                static_cast<void>(reopen_committed_bytes(previous_candidates, sequence));
            } else {
                rollback();
            }
            fail_stopped = true;
            processed.receipt.ingress_sequence = 0U;
            processed.receipt.error = CommandError::JournalFailure;
            return processed;
        }

        if (!recovery_unreconciled.empty()) {
            if (const auto* reconciliation = std::get_if<ReconciliationEvent>(&payload)) {
                recovery_unreconciled.erase(reconciliation->child);
            }
            std::erase_if(
                recovery_unreconciled,
                [this](const ChildOrderId child_id) {
                    return core->child_terminal(child_id);
                });
        }
        processed.receipt.journal_record_id = commit.last_record_id;
        last_committed_record_id = commit.last_record_id;
        last_committed_batch_id = commit.batch_id;
        ++batches_since_checkpoint;
        if (checkpoint_writer && batches_since_checkpoint >= checkpoint_interval_batches) {
            try {
                if (state_tracker.materialize_committed_sxrs(state_image)) {
                    checkpoint_writer->write(commit.last_record_id, commit.batch_id, state_image);
                    batches_since_checkpoint = 0U;
                }
            } catch (const std::exception&) {
                // The journal batch is already durable. A checkpoint is only
                // a replay optimization and is retried after the next batch.
            }
        }

        for (auto& held : std::span{reservations}.first(normal_count)) {
            if (!held.queue->commit(
                    std::move(held.reservation),
                    prepared_egress[held.effect_index])) {
                fail_stopped = true;
                processed.receipt.error = CommandError::JournalFailure;
                return processed;
            }
        }
        for (std::size_t index = 0U; index < applied.effects.size(); ++index) {
            const CoreEffect& effect = applied.effects[index];
            if (!is_cancel_effect(effect)) {
                continue;
            }
            const VenueId venue = effect_venue(effect);
            const auto queue = egress.find(venue);
            if (queue == egress.end() ||
                !queue->second->try_push_cancel(prepared_egress[index])) {
                fail_stopped = true;
                processed.receipt.error = CommandError::JournalFailure;
                return processed;
            }
        }

        processed.receipt.status = CommandStatus::Accepted;
        processed.receipt.error = CommandError::None;
        processed.reports = applied.reports;
        processed.dispatch_attempt_id = applied.dispatch_attempt_id;
        return processed;
    }

    void enqueue_reports(std::span<const ParentReport> reports) {
        if (reports.empty() || !report_sink_active.load(std::memory_order_acquire)) {
            return;
        }
        for (const auto& report : reports) {
            QueuedParentReport queued;
            queued.assign(report);
            if (!report_queue->wait_push(ReportWork{queued})) {
                fail_stopped = true;
                throw std::runtime_error("runtime report worker is stopped");
            }
        }
    }

    CommandReceipt process_reported(
        CoreEventPayload payload,
        const bool public_command,
        const std::uint64_t observation_time_ns = 0U) {
        auto result = process_on_coordinator(
            std::move(payload), public_command, observation_time_ns);
        enqueue_reports(result.reports);
        return result.receipt;
    }

    Admission admission_for(const AdapterEventPayload& event) {
        return std::visit(
            [this](const auto& payload) -> Admission {
                using T = std::decay_t<decltype(payload)>;
                if constexpr (std::is_same_v<T, RuntimeViewPublishedEvent>) {
                    const auto found = venue_ingress.find(payload.view.venue);
                    if (found == venue_ingress.end()) {
                        return Admission{nullptr, false, false};
                    }
                    const bool not_live =
                        payload.view.market_data_state != MarketDataState::Live ||
                        !payload.view.feed_sufficiently_fresh ||
                        !payload.view.book.has_value() ||
                        payload.view.book->feed_state != MarketDataState::Live;
                    return Admission{
                        found->second.market_data.get(), not_live, true};
                } else if constexpr (
                    std::is_same_v<T, OrderEntrySessionEvent>) {
                    const auto found = venue_ingress.find(payload.venue);
                    if (found == venue_ingress.end()) {
                        return Admission{nullptr, false, false};
                    }
                    return Admission{
                        found->second.order_entry.get(),
                        payload.state != OrderEntryState::Ready,
                        true};
                } else if constexpr (
                    std::is_same_v<T, LocalDispatchEvent>) {
                    const auto found = venue_ingress.find(payload.result.venue);
                    return found == venue_ingress.end()
                               ? Admission{nullptr, false, false}
                               : Admission{
                                     found->second.order_entry.get(), false, true};
                } else if constexpr (
                    std::is_same_v<T, ExecutionReportEvent>) {
                    const auto found = venue_ingress.find(payload.report.venue);
                    return found == venue_ingress.end()
                               ? Admission{nullptr, false, false}
                               : Admission{
                                     found->second.order_entry.get(), false, true};
                } else {
                    // Timeouts and reconciliation are risk/recovery control
                    // events. They use reserved global capacity.
                    return Admission{nullptr, true, true};
                }
            },
            event);
    }

    std::optional<bool> publish_admitted(
        AdapterEventPayload event,
        const std::uint64_t observation_time_ns) {
        const Admission admission = admission_for(event);
        if (!admission.valid) {
            return false;
        }
        if (admission.gate != nullptr) {
            const bool acquired = admission.critical
                                      ? admission.gate->wait_acquire()
                                      : admission.gate->try_acquire();
            if (!acquired) {
                return std::nullopt;
            }
        }

        struct GateLease {
            runtime::CapacityGate* gate;
            ~GateLease() { if (gate) gate->release(); }
        } lease{admission.gate};

        auto apply = [&] {
            std::optional<ChildOrderId> reconciled_child;
            if (const auto* reconciliation =
                    std::get_if<ReconciliationEvent>(&event);
                reconciliation != nullptr) {
                reconciled_child = reconciliation->child;
            }
            CoreEventPayload core_event = std::visit(
                [](auto&& payload) -> CoreEventPayload {
                    return CoreEventPayload{
                        std::forward<decltype(payload)>(payload)};
                },
                std::move(event));
            Processed processed = process_on_coordinator(
                std::move(core_event), false, observation_time_ns);
            if (processed.receipt.accepted() &&
                reconciled_child.has_value()) {
                recovery_unreconciled.erase(*reconciled_child);
            }
            enqueue_reports(processed.reports);
            return processed.receipt.accepted();
        };
        return invoke(apply, admission.critical ? AdmissionMode::Critical : AdmissionMode::TryNormal);
    }

    CommandReceipt set_venue_admin_on_coordinator(
        const VenueId venue,
        const AdminState state) {
        require_coordinator();
        Processed processed;
        const auto routes = rib.routes();
        const auto existing = std::find_if(
            routes.begin(),
            routes.end(),
            [venue](const RouteConfig& route) { return route.venue == venue; });
        if (existing == routes.end()) {
            processed.receipt.error = CommandError::InvalidCommand;
            return processed.receipt;
        }
        const AdminState previous_admin = existing->admin_state;
        const std::uint64_t previous_revision = rib.revision();
        if (!rib.set_admin(venue, state)) {
            processed.receipt.error = CommandError::InvalidCommand;
            return processed.receipt;
        }
        const auto published = compiler.compile(rib);
        processed = process_on_coordinator(
            CandidateTablePublishedEvent{published}, false);
        if (!processed.receipt.accepted()) {
            if (!rib.set_admin(venue, previous_admin) ||
                !rib.restore_revision(previous_revision)) {
                fail_stopped = true;
                processed.receipt.error = CommandError::JournalFailure;
            }
            compiler.rollback_to(candidates);
        }
        enqueue_reports(processed.reports);
        return processed.receipt;
    }

    std::optional<QueuedEffect> poll_egress_on_coordinator(
        const VenueId venue,
        const bool cancel_only = false) {
        require_coordinator();
        const auto found = egress.find(venue);
        if (found == egress.end() || fail_stopped) {
            return std::nullopt;
        }
        auto& queue = *found->second;
        auto pending = cancel_only ? queue.try_peek_cancel() : queue.try_peek();
        // A prepared new can be canceled locally. A queued cancel can also
        // race a terminal fill. Neither needs another venue transmission.
        while (pending && core->child_terminal(pending->value.child)) {
            if (!queue.consume(*pending)) {
                fail_stopped = true;
                return std::nullopt;
            }
            if (pending->lane == runtime::EgressClass::new_or_replacement) {
                if (!pending_normal_dispatches) {
                    fail_stopped = true;
                    return std::nullopt;
                }
                --pending_normal_dispatches;
            }
            pending = cancel_only ? queue.try_peek_cancel() : queue.try_peek();
        }
        if (!pending.has_value()) {
            return std::nullopt;
        }

        auto& effect = pending->value;
        dispatch_start.ingress_sequence = 0U;
        dispatch_start.observation_time_ns = 0U;
        effect.start(std::get<DispatchStartedEvent>(dispatch_start.payload));
        Processed started = process_event_on_coordinator(dispatch_start, false);
        if (!started.receipt.accepted()) {
            if (started.receipt.error == CommandError::IngressSaturated) return std::nullopt;
            fail_stopped = true;
            return std::nullopt;
        }
        if (!queue.consume(*pending)) {
            fail_stopped = true;
            return std::nullopt;
        }
        effect.attempt = started.dispatch_attempt_id;
        enqueue_reports(started.reports);
        return effect;
    }

    RouterControlSnapshot inspect_control_on_coordinator() {
        require_coordinator();
        publish_credits();
        const std::uint64_t observed_at_ns = sample_observation_time_ns();
        const SorSnapshot snap = core->snapshot();
        const auto forwarder_ctrl = core->control_view(observed_at_ns);
        const auto& rk = core->route_kernel();

        RouterControlSnapshot out;
        out.observation_time_ns = observed_at_ns;
        out.last_ingress_sequence = snap.last_ingress_sequence;
        out.last_dispatch_attempt_id = snap.last_dispatch_attempt_id;
        out.rib_revision = rib.revision();
        out.candidate_table_generation =
            candidates ? candidates->generation() : snap.candidate_table_generation;
        out.candidate_table_source_rib_revision =
            candidates ? candidates->source_rib_revision() : 0U;
        out.risk_generation = snap.risk_generation;
        out.recovery_pending = recovery_is_pending;
        out.recovery_unreconciled_children = recovery_unreconciled.size();
        out.routing_enabled = snap.routing_enabled;
        out.kill_switch = snap.kill_switch;
        out.failed = fail_stopped;
        out.execution_dedup_capacity = snap.execution_dedup_capacity;
        out.execution_dedup_occupied = snap.execution_dedup_occupied;
        out.execution_dedup_reserved = snap.execution_dedup_reserved;
        out.execution_capacity_refusals = snap.execution_capacity_refusals;

        const auto routes_span = rib.routes();
        out.rib_routes.assign(routes_span.begin(), routes_span.end());
        if (candidates) {
            const auto entries_span = candidates->entries();
            out.fib_entries.assign(entries_span.begin(), entries_span.end());
        }

        out.instruments.reserve(configured_instruments.size());
        for (const auto& inst : configured_instruments) {
            RoutingAlgorithm algorithm = RoutingAlgorithm::Unassigned;
            for (const auto& assigned : core_configuration.algorithms) {
                if (assigned.instrument == inst.id) {
                    algorithm = assigned.algorithm;
                    break;
                }
            }
            const auto counters = rk.instrument_counters(inst.id);
            out.instruments.push_back(InstrumentControlSnapshot{
                inst.id,
                inst.canonical_symbol,
                algorithm,
                inst.risk,
                counters.gross_outstanding,
                counters.open_parents,
                counters.open_children,
            });
        }

        out.venues.reserve(configured_venues.size());
        for (const auto& venue_cfg : configured_venues) {
            AdminState active_admin = venue_cfg.admin_state;
            for (const auto& route : routes_span) {
                if (route.venue == venue_cfg.id) {
                    active_admin = route.admin_state;
                    break;
                }
            }
            bool session_published = false;
            std::uint64_t session_epoch = 1U;
            OrderEntryState session_state = OrderEntryState::Disconnected;
            for (const auto& session : forwarder_ctrl.sessions) {
                if (session.venue == venue_cfg.id) {
                    session_published = session.published;
                    session_epoch = session.session_epoch;
                    session_state = session.state;
                    break;
                }
            }
            std::size_t pending_normal = 0U;
            std::size_t pending_cancel = 0U;
            std::size_t avail_normal = 0U;
            std::size_t avail_cancel = 0U;
            if (const auto q = egress.find(venue_cfg.id); q != egress.end()) {
                pending_normal = q->second->pending_normal();
                pending_cancel = q->second->pending_cancel();
                const auto credits = q->second->available_credits();
                avail_normal = credits.first;
                avail_cancel = credits.second;
            }
            const auto counters = rk.venue_counters(venue_cfg.id);
            out.venues.push_back(VenueControlSnapshot{
                venue_cfg.id,
                venue_cfg.name,
                venue_cfg.admin_state,
                active_admin,
                venue_cfg.risk,
                counters.outstanding,
                session_published,
                session_epoch,
                session_state,
                pending_normal,
                pending_cancel,
                avail_normal,
                avail_cancel,
            });
        }

        out.adjacency_slots.reserve(forwarder_ctrl.slots.size());
        for (const auto& item : forwarder_ctrl.slots) {
            const auto& slot = item.slot;
            ForwardingAdjacencySlotSnapshot adj;
            adj.instrument = slot.instrument;
            adj.venue = slot.venue;
            adj.adjacency_generation = slot.adjacency_generation;
            adj.source_health_generation = slot.source_health_generation;
            adj.market_data_state = slot.market_data_state;
            adj.order_entry_state = slot.order_entry_state;
            adj.egress_state = slot.egress_state;
            adj.instrument_state = slot.instrument_state;
            adj.has_book = slot.has_book;
            adj.source_healthy = slot.source_healthy;
            adj.fresh = item.fresh;
            adj.session_intervened = item.session_intervened;
            adj.risk_allowed = slot.risk_allowed;
            if (slot.has_book) {
                adj.book_recovery_generation = slot.book.recovery_generation;
                adj.book_next_sequence = slot.book.next_sequence;
                adj.bid_count = slot.book.bid_count;
                adj.ask_count = slot.book.ask_count;
                adj.bids = slot.book.bids;
                adj.asks = slot.book.asks;
                if (slot.book.bid_count > 0U) {
                    adj.best_bid_price = slot.book.bids[0].price;
                    adj.best_bid_quantity = slot.book.bids[0].quantity;
                }
                if (slot.book.ask_count > 0U) {
                    adj.best_ask_price = slot.book.asks[0].price;
                    adj.best_ask_quantity = slot.book.asks[0].quantity;
                }
            }
            adj.normal_tx_credits = slot.normal_tx_credits;
            adj.cancel_reserved_tx_credits = slot.cancel_reserved_tx_credits;
            out.adjacency_slots.push_back(adj);
        }

        out.parents = snap.parents;
        out.children = snap.children;
        return out;
    }

    bool flush_checkpoint_on_coordinator() {
        require_coordinator();
        if (fail_stopped) {
            return false;
        }
        if (!checkpoint_writer || !has_durable_base ||
            last_committed_record_id == 0U || last_committed_batch_id == 0U) {
            return true;
        }
        if (batches_since_checkpoint == 0U &&
            std::filesystem::exists(checkpoint_path)) {
            return true;
        }
        try {
            if (!state_tracker.materialize_committed_sxrs(state_image)) {
                return false;
            }
            checkpoint_writer->write(
                last_committed_record_id, last_committed_batch_id, state_image);
            batches_since_checkpoint = 0U;
            return true;
        } catch (...) {
            return false;
        }
    }

    bool complete_recovery_on_coordinator() {
        require_coordinator();
        if (fail_stopped) {
            return false;
        }
        if (!recovery_is_pending) {
            return true;
        }
        const std::uint64_t observed_at_ns = sample_observation_time_ns();
        if (!recovery_unreconciled.empty() ||
            !core->recovery_consistent(observed_at_ns)) {
            return false;
        }
        CoreEvent gate{0U, RoutingGateEvent{true}, observed_at_ns};
        Processed processed =
            process_event_on_coordinator(gate, false);
        if (processed.receipt.accepted()) {
            recovery_is_pending = false;
        }
        enqueue_reports(processed.reports);
        return processed.receipt.accepted();
    }

    void change_report_sink(IParentReportSink* sink) {
        auto completed = std::make_shared<std::promise<void>>();
        auto future = completed->get_future();
        if (!report_queue->wait_push(
                ReportWork{SinkChange{sink, std::move(completed)}})) {
            throw std::runtime_error("runtime report worker is stopped");
        }
        future.get();
    }
};

SorRuntime::SorRuntime(
    RuntimeConfiguration configuration,
    std::shared_ptr<const adapters::WireIdentityFactory>
        input_wire_identity_factory)
    : SorRuntime(std::move(configuration), std::move(input_wire_identity_factory), nullptr) {}

SorRuntime::SorRuntime(RuntimeConfiguration configuration,
    std::shared_ptr<const adapters::WireIdentityFactory> input_wire_identity_factory,
    std::unique_ptr<recorder::ICommitLog> transition_log)
    : impl_(std::make_unique<Impl>(
          std::move(configuration),
          std::move(input_wire_identity_factory), std::move(transition_log))) {}

SorRuntime::~SorRuntime() = default;
SorRuntime::SorRuntime(SorRuntime&&) noexcept = default;
SorRuntime& SorRuntime::operator=(SorRuntime&&) noexcept = default;

CommandReceipt SorRuntime::submit(
    const ParentOrder& order,
    const std::uint64_t observation_time_ns) {
    auto result = impl_->invoke_try([this, order, observation_time_ns] {
        return impl_->process_reported(
            ParentSubmitEvent{order}, true, observation_time_ns);
    });
    if (!result.has_value()) {
        CommandReceipt saturated;
        saturated.error = CommandError::IngressSaturated;
        return saturated;
    }

    return *result;
}

CommandReceipt SorRuntime::cancel(
    const ParentOrderId parent,
    const std::uint64_t observation_time_ns) {
    auto result = impl_->invoke_wait(
        [this, parent, observation_time_ns] {
            return impl_->process_reported(
                ParentCancelEvent{parent}, true, observation_time_ns);
        },
        true);

    return result;
}

CommandReceipt SorRuntime::replace(
    const ParentReplace& replacement,
    const std::uint64_t observation_time_ns) {
    auto result = impl_->invoke_try([this, replacement, observation_time_ns] {
        return impl_->process_reported(
            ParentReplaceEvent{replacement}, true, observation_time_ns);
    });
    if (!result.has_value()) {
        CommandReceipt saturated;
        saturated.error = CommandError::IngressSaturated;
        return saturated;
    }

    return *result;
}

RouteTrace SorRuntime::trace(const ParentOrder& order) const {
    return impl_->invoke_wait([this, order] {
        impl_->require_coordinator();
        impl_->publish_credits();
        return impl_->core->trace(order, impl_->sample_observation_time_ns());
    });
}

SorSnapshot SorRuntime::inspect() const {
    return impl_->invoke_wait([this] {
        impl_->require_coordinator();
        return impl_->core->snapshot();
    });
}

RouterControlSnapshot SorRuntime::inspect_control() const {
    return impl_->invoke_wait([this] {
        return impl_->inspect_control_on_coordinator();
    });
}

void SorRuntime::set_report_sink(IParentReportSink& sink) {
    impl_->change_report_sink(&sink);
}

void SorRuntime::clear_report_sink() {
    impl_->change_report_sink(nullptr);
}

CommandReceipt SorRuntime::set_venue_admin(
    const VenueId venue,
    const AdminState state) {
    const bool critical = state == AdminState::Down;
    if (critical) {
        auto result = impl_->invoke_wait(
            [this, venue, state] {
                return impl_->set_venue_admin_on_coordinator(venue, state);
            },
            true);

        return result;
    }
    auto result = impl_->invoke_try([this, venue, state] {
        return impl_->set_venue_admin_on_coordinator(venue, state);
    });
    if (!result.has_value()) {
        CommandReceipt saturated;
        saturated.error = CommandError::IngressSaturated;
        return saturated;
    }

    return *result;
}

CommandReceipt SorRuntime::set_kill_switch(
    const bool active,
    std::string reason) {
    if (active) {
        auto result = impl_->invoke_wait(
            [this, active, reason = std::move(reason)]() mutable {
                return impl_->process_reported(
                    KillSwitchEvent{active, std::move(reason)}, false);
            },
            true);

        return result;
    }
    auto result = impl_->invoke_try(
        [this, active, reason = std::move(reason)]() mutable {
            return impl_->process_reported(
                KillSwitchEvent{active, std::move(reason)}, false);
        });
    if (!result.has_value()) {
        CommandReceipt saturated;
        saturated.error = CommandError::IngressSaturated;
        return saturated;
    }

    return *result;
}

bool SorRuntime::publish(
    AdapterEventPayload event,
    const std::uint64_t observation_time_ns) {
    auto result = impl_->publish_admitted(std::move(event), observation_time_ns);
    if (!result.has_value()) {
        return false;
    }

    return *result;
}

std::optional<CoreEffect> SorRuntime::poll_egress(const VenueId venue) {
    auto result = impl_->invoke_wait([this, venue] {
        return impl_->poll_egress_on_coordinator(venue);
    });

    if (!result) return std::nullopt;
    CoreEffect effect;
    if (result->kind == adapters::DispatchAttemptKind::Cancel) effect.emplace<DispatchCancelEffect>();
    result->write_into(effect);
    return effect;
}

SorRuntime::EgressBuffer::EgressBuffer(const Impl* runtime, VenueId venue, std::size_t symbol_length)
    : runtime_(runtime), venue_(venue) {
    auto& send = std::get<DispatchNewEffect>(new_order_).intent;
    auto& cancel = std::get<DispatchCancelEffect>(cancel_).intent;
    send.wire_order_id.reserve(adapters::kMaximumWireOrderIdLength);
    cancel.original_wire_order_id.reserve(adapters::kMaximumWireOrderIdLength);
    cancel.cancel_wire_order_id.reserve(adapters::kMaximumWireOrderIdLength);
    send.wire_symbol.reserve(symbol_length);
    cancel.wire_symbol.reserve(symbol_length);
}

SorRuntime::EgressBuffer SorRuntime::prepare_egress(const VenueId venue) const {
    if (!impl_->egress.contains(venue)) throw std::invalid_argument("unknown egress venue");
    std::size_t symbol_length{};
    for (const auto& symbol : impl_->wire_symbols) symbol_length = std::max(symbol_length, symbol.size());
    return EgressBuffer(impl_.get(), venue, symbol_length);
}

const CoreEffect* SorRuntime::poll_egress_into(EgressBuffer& buffer) {
    if (buffer.runtime_ != impl_.get()) throw std::invalid_argument("egress buffer belongs to a different runtime");
    auto result = impl_->invoke_wait([this, venue = buffer.venue_] {
        return impl_->poll_egress_on_coordinator(venue, false);
    });
    if (!result) return nullptr;
    auto& output = result->kind == adapters::DispatchAttemptKind::Cancel ? buffer.cancel_ : buffer.new_order_;
    result->write_into(output);
    return &output;
}

const CoreEffect* SorRuntime::poll_cancel_egress_into(EgressBuffer& buffer) {
    if (buffer.runtime_ != impl_.get()) throw std::invalid_argument("egress buffer belongs to a different runtime");
    auto result = impl_->invoke_wait([this, venue = buffer.venue_] {
        return impl_->poll_egress_on_coordinator(venue, true);
    });
    if (!result) return nullptr;
    auto& output = buffer.cancel_;
    result->write_into(output);
    return &output;
}

std::size_t SorRuntime::pending_cancel_egress_count() const {
    std::size_t total = 0U;
    for (const auto& [venue, queue] : impl_->egress) {
        static_cast<void>(venue);
        total += queue->pending_cancel();
    }
    return total;
}

std::size_t SorRuntime::pending_cancel_egress_count(const VenueId venue) const {
    const auto found = impl_->egress.find(venue);
    return found == impl_->egress.end() ? 0U : found->second->pending_cancel();
}

bool SorRuntime::flush_checkpoint() {
    return impl_->invoke_wait([this] {
        return impl_->flush_checkpoint_on_coordinator();
    });
}

bool SorRuntime::complete_recovery() {
    auto result = impl_->invoke_wait([this] {
        return impl_->complete_recovery_on_coordinator();
    });

    return result;
}

bool SorRuntime::recovery_pending() const {
    return impl_->invoke_wait([this] {
        impl_->require_coordinator();
        return impl_->recovery_is_pending;
    });
}

bool SorRuntime::failed() const {
    return impl_->invoke_wait([this] {
        impl_->require_coordinator();
        return impl_->fail_stopped;
    });
}

std::uint64_t SorRuntime::report_callback_failures() const {
    return impl_->report_callback_failure_count.load(std::memory_order_relaxed);
}

}  // namespace sorx

