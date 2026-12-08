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

std::vector<std::byte> runtime_state_prefix(
    const RouteRib& rib,
    const CandidateTable& candidates) {
    std::map<VenueId, AdminState> venue_admin;
    for (const auto& route : rib.routes()) {
        const auto [found, inserted] =
            venue_admin.emplace(route.venue, route.admin_state);
        if (!inserted && found->second != route.admin_state) {
            throw std::logic_error(
                "RIB venue has inconsistent administrative state");
        }
    }
    std::vector<std::byte> output;
    put_u32(output, runtime_state_magic);
    put_u16(output, runtime_state_version);
    put_u64(output, rib.revision());
    put_u64(output, candidates.generation());
    put_u32(output, static_cast<std::uint32_t>(venue_admin.size()));
    for (const auto& [venue, state] : venue_admin) {
        put_u32(output, venue.value());
        put_u8(output, static_cast<std::uint8_t>(state));
    }
    return output;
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

    struct SinkChange final {
        IParentReportSink* sink{};
        std::shared_ptr<std::promise<void>> completed;
    };

    using ReportWork = std::variant<ParentReport, SinkChange>;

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
    std::shared_ptr<const adapters::WireIdentityFactory>
        wire_identity_factory;
    std::shared_ptr<const CandidateTable> candidates;
    std::unique_ptr<detail::EmbeddedForwarder> core;
    std::filesystem::path checkpoint_path;
    std::optional<persistence::CheckpointWriter> checkpoint_writer;
    std::size_t checkpoint_interval_batches{};
    std::size_t batches_since_checkpoint{};
    // A successful durable append swaps these images. A failed operation
    // restores from the last commit without making another pre-command copy.
    std::vector<std::byte> committed_image;
    std::size_t committed_core_offset{};
    std::vector<std::byte> state_image;
    persistence::StateDeltaEncoder delta_encoder;
    std::vector<std::byte> delta_bytes;
    std::vector<std::byte> packed_base;
    bool has_durable_base{};
    std::size_t pending_normal_dispatches{};
    std::size_t dispatch_slots_per_child{};
    std::vector<std::byte> image_prefix;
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
        const auto checkpoint = checkpoint_path.empty() ? std::nullopt :
            persistence::CheckpointStore::read(checkpoint_path, journal.header());
        if (checkpoint.has_value()) {
            if (checkpoint->last_record_id > replay.last_record_id ||
                checkpoint->last_batch_id > replay.last_batch_id) {
                throw persistence::IncompatibleJournal(
                    "checkpoint is ahead of the journal");
            }
            committed_image = checkpoint->payload;
            restored_record_id = checkpoint->last_record_id;
        }
        for (const auto& record : replay.records) {
            if (record.record_id <= restored_record_id) continue;
            if (record.type != runtime_state_record_type && record.type != runtime_delta_record_type &&
                record.type != runtime_packed_base_record_type) continue;
            if (record.version != runtime_state_version)
                throw persistence::IncompatibleJournal("unsupported runtime state version");
            if (record.type == runtime_state_record_type) {
                committed_image = record.payload;
            } else if (record.type == runtime_packed_base_record_type) {
                if (!persistence::decode_state_base(record.payload, committed_image))
                    throw persistence::JournalCorruption("invalid packed runtime recovery base");
            } else if (committed_image.empty() ||
                       !persistence::apply_state_delta(committed_image, record.payload, committed_image)) {
                throw persistence::JournalCorruption("runtime delta does not match the preceding recovery image");
            }
            restored_record_id = record.record_id;
        }
        if (!committed_image.empty()) {
            restored = decode_runtime_state(committed_image);
            committed_core_offset = committed_image.size() - restored->core_state.size();
            has_durable_base = true;
        }
        if (restored_record_id != replay.last_record_id || (!restored && !replay.records.empty()))
            throw persistence::IncompatibleJournal("journal has no complete final runtime state");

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
        while (auto work = coordinator_queue->wait_pop()) {
            work->run(work->context);
        }
    }

    void report_loop() noexcept {
        IParentReportSink* sink = nullptr;
        while (auto work = report_queue->wait_pop()) {
            std::visit(
                [this, &sink](auto& item) {
                    using T = std::decay_t<decltype(item)>;
                    if constexpr (std::is_same_v<T, SinkChange>) {
                        sink = item.sink;
                        item.completed->set_value();
                    } else if (sink) {
                        try {
                            sink->on_parent_report(item);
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
            next_ingress_sequence =
                core->snapshot().last_ingress_sequence + 1U;
            core->begin_recovery();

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
            const auto replay = journal.replay();
            std::uint64_t restored_record_id = 0U;
            std::vector<std::byte> image;
            const auto checkpoint = checkpoint_path.empty() ? std::nullopt :
                persistence::CheckpointStore::read(checkpoint_path, journal.header());
            if (checkpoint.has_value() &&
                checkpoint->last_record_id <= replay.last_record_id &&
                checkpoint->last_batch_id <= replay.last_batch_id) {
                image = checkpoint->payload;
                restored_record_id = checkpoint->last_record_id;
            }
            for (const auto& record : replay.records) {
                if (record.record_id <= restored_record_id) continue;
                if (record.type != runtime_state_record_type &&
                    record.type != runtime_delta_record_type &&
                    record.type != runtime_packed_base_record_type) continue;
                if (record.version != runtime_state_version) return false;
                if (record.type == runtime_state_record_type) {
                    image = record.payload;
                } else if (record.type == runtime_packed_base_record_type) {
                    if (!persistence::decode_state_base(record.payload, image)) return false;
                } else if (image.empty() ||
                           !persistence::apply_state_delta(image, record.payload, image)) {
                    return false;
                }
                restored_record_id = record.record_id;
            }
            if (image.empty()) {
                if (!replay.records.empty()) return false;
                candidates = std::move(fallback_candidates);
                image_fib_generation = 0U;
                core = std::make_unique<detail::EmbeddedForwarder>(
                    core_configuration, candidates, wire_identity_factory);
                core->begin_recovery();
                committed_image.clear();
                committed_core_offset = 0U;
                has_durable_base = false;
                next_ingress_sequence = fallback_sequence;
                return true;
            }
            if (restored_record_id != replay.last_record_id) return false;
            const SavedRuntimeState saved = decode_runtime_state(image);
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
            committed_core_offset = image.size() - saved.core_state.size();
            committed_image = std::move(image);
            has_durable_base = true;
            next_ingress_sequence = core->snapshot().last_ingress_sequence + 1U;
            return true;
        } catch (...) {
            return false;
        }
    }

    void rollback_core(
        std::shared_ptr<const CandidateTable> previous_candidates,
        const std::uint64_t sequence, const CoreEventPayload& payload) noexcept {
        require_coordinator();
        try {
            if (!has_durable_base) {
                candidates = std::move(previous_candidates);
                image_fib_generation = 0;
                core = std::make_unique<detail::EmbeddedForwarder>(
                    core_configuration, candidates, wire_identity_factory);
                core->begin_recovery();
                core->save_state_into(committed_image);
                next_ingress_sequence = sequence;
                return;
            }
            const auto bytes = std::span{committed_image}.subspan(committed_core_offset);
            if (std::holds_alternative<RuntimeViewPublishedEvent>(payload) ||
                std::holds_alternative<OrderEntrySessionEvent>(payload) ||
                std::holds_alternative<CandidateTablePublishedEvent>(payload)) {
                candidates = std::move(previous_candidates);
                image_fib_generation = 0;
                core = std::make_unique<detail::EmbeddedForwarder>(
                    core_configuration, candidates, wire_identity_factory);
                core->restore_state(bytes);
            } else {
                core->restore_committed_forwarding(bytes);
            }
            next_ingress_sequence = sequence;
        } catch (...) {
            fail_stopped = true;
            next_ingress_sequence = sequence;
        }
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
        publish_credits();
        if (state_image.capacity() == 0) {
            const auto maximum = core->maximum_saved_state_size() + 64 + egress.size() * 5;
            committed_image.reserve(maximum);
            state_image.reserve(maximum);
            delta_bytes.reserve(maximum);
            if (journal.bounded()) packed_base.reserve(maximum);
            if (!has_durable_base) core->save_state_into(committed_image);
            for (const auto& [venue, _] : egress) cancel_counts.emplace(venue, 0);
            // New dispatch changes only scalar fields in the current child, owner counters
            // and up to three credits per venue. Each scalar can straddle two words.
            // Its audit input contains fixed fields and the child's bounded wire ID.
            const auto changed_words = 2 * (18 + 3 * egress.size());
            const auto payload_bytes = 72 + adapters::kMaximumWireOrderIdLength + 20 + 12 * changed_words;
            dispatch_slots_per_child = persistence::TransitionJournal::slots_for_payload(2, payload_bytes);
        }
        const auto previous_candidates = candidates;
        const auto rollback = [&] { rollback_core(previous_candidates, sequence, payload); };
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
                if (applied.rejected_before_mutation) next_ingress_sequence = sequence;
                else rollback();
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
                image_prefix = runtime_state_prefix(rib, *candidates);
                image_fib_generation = candidates->generation();
            }
            state_image.assign(image_prefix.begin(), image_prefix.end());
            put_u32(state_image, 0);
            const auto start = state_image.size();
            core->save_state_into(state_image);
            if (state_image.size() - start > UINT32_MAX) throw std::length_error("runtime checkpoint too large");
            support::put_be32(state_image.data() + start - 4, static_cast<std::uint32_t>(state_image.size() - start));
            std::array<persistence::RecordView, 4 * dataplane::kMaximumCandidatesPerInstrument + 16> records{};
            std::size_t count{};
            for (const auto& record : applied.records)
                records.at(count++) = {static_cast<persistence::RecordType>(record.kind),
                                       kDeterministicRecordVersion,
                                       record.ingress_sequence, record.payload};
            records.at(count++) = {runtime_state_record_type, runtime_state_version, sequence, state_image};
            const auto full = std::span{records}.first(count);
            if (journal.bounded() && delta_encoder.encode_base(state_image, packed_base) &&
                packed_base.size() < state_image.size())
                full.back() = {runtime_packed_base_record_type, runtime_state_version, sequence, packed_base};
            auto delta_records = records;
            const auto delta = std::span{delta_records}.first(count);
            const bool starts_new = started && started->kind == adapters::DispatchAttemptKind::New;
            const bool encoded = has_durable_base && (starts_new
                ? delta_encoder.encode_words(committed_image, state_image, delta_bytes)
                : delta_encoder.encode(committed_image, state_image, delta_bytes));
            delta.back() = {runtime_delta_record_type, runtime_state_version, sequence, delta_bytes};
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
                for (const auto& record : full.first(count - 1)) audit_bytes += 16 + record.payload.size();
                const auto extra = max_audit - std::min(max_audit, audit_bytes);
                lifecycle = growth > UINT32_MAX - extra ? UINT32_MAX : growth + extra;
            }
            const bool admits_history = std::holds_alternative<ParentSubmitEvent>(payload) ||
                std::holds_alternative<ParentReplaceEvent>(payload) ||
                normal_count != 0U ||
                (growth && lane == recorder::DurabilityLane::Normal && !starts_new) ||
                (growth && growth >= growth_before && std::holds_alternative<ExecutionReportEvent>(payload));
            const bool admission_fits = !journal.bounded() || !admits_history ||
                journal.can_admit_new(full, held, lifecycle, prior_held);
            bool use_base = !encoded || delta_bytes.size() >= full.back().payload.size() ||
                            journal.should_refresh_base(full, delta, lane, held, prior_held, lifecycle);
            if (starts_new && encoded && !journal.can_append(full, lane, held, true, prior_held)) use_base = false;
            const auto chosen = use_base ? full : delta;
            if (!admission_fits || !journal.can_append(chosen, lane, held, use_base, prior_held)) {
                rollback();
                processed.receipt.ingress_sequence = 0;
                processed.receipt.error = fail_stopped
                    ? CommandError::JournalFailure
                    : CommandError::IngressSaturated;
                return processed;
            }
            append_attempted = true;
            commit = journal.append_batch(chosen, lane, use_base);
            has_durable_base = true;
            pending_normal_dispatches = pending;
            committed_image.swap(state_image);
            committed_core_offset = start;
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
        ++batches_since_checkpoint;
        if (checkpoint_writer && batches_since_checkpoint >= checkpoint_interval_batches) {
            try {
                checkpoint_writer->write(commit.last_record_id, commit.batch_id, committed_image);
                batches_since_checkpoint = 0U;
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
        for (const auto& report : reports) {
            if (!report_queue->wait_push(ReportWork{report})) {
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
        const std::vector<RouteConfig> previous_routes(
            rib.routes().begin(), rib.routes().end());
        const std::uint64_t previous_revision = rib.revision();
        if (!rib.set_admin(venue, state)) {
            processed.receipt.error = CommandError::InvalidCommand;
            return processed.receipt;
        }
        const auto published = compiler.compile(rib);
        processed = process_on_coordinator(
            CandidateTablePublishedEvent{published}, false);
        if (!processed.receipt.accepted()) {
            std::vector<RouteValidationError> errors;
            if (!rib.replace_all(previous_routes, errors) ||
                !rib.restore_revision(previous_revision)) {
                fail_stopped = true;
                processed.receipt.error = CommandError::JournalFailure;
            }
        }
        enqueue_reports(processed.reports);
        return processed.receipt;
    }

    std::optional<QueuedEffect> poll_egress_on_coordinator(
        const VenueId venue) {
        require_coordinator();
        const auto found = egress.find(venue);
        if (found == egress.end() || fail_stopped) {
            return std::nullopt;
        }
        auto& queue = *found->second;
        auto pending = queue.try_peek();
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
            pending = queue.try_peek();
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
        return impl_->poll_egress_on_coordinator(venue);
    });
    if (!result) return nullptr;
    auto& output = result->kind == adapters::DispatchAttemptKind::Cancel ? buffer.cancel_ : buffer.new_order_;
    result->write_into(output);
    return &output;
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

