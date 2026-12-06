// Included in route_kernel.cpp, where the private reservation slots are defined.
struct RouteKernel::AccountRisk {
    risk::RiskKernelConfig config;
    std::vector<risk::AccountRiskConfig> accounts;
    std::vector<risk::ClientRiskConfig> clients;
    std::vector<InstrumentId> restricted;
    risk::RiskKernel kernel;
    std::vector<risk::RecoveredAccountRiskState> snapshot_accounts;
    std::vector<risk::RecoveredClientRiskState> snapshot_clients;
    std::vector<risk::RecoveredParentRiskState> snapshot_parents;
    std::vector<risk::RecoveredDedupeRiskState> snapshot_requests;

    AccountRisk(risk::RiskKernelConfig cfg, std::span<const risk::AccountRiskConfig> a,
        std::span<const risk::ClientRiskConfig> c, std::span<const InstrumentId> r)
        : config(cfg), accounts(a.begin(), a.end()), clients(c.begin(), c.end()),
          restricted(r.begin(), r.end()), kernel(config, accounts, clients, restricted),
          snapshot_accounts(accounts.size()), snapshot_clients(clients.size()),
          snapshot_parents(cfg.active_parent_capacity), snapshot_requests(cfg.dedupe_capacity) {}
};

risk::RiskKernel& RouteKernel::configure_account_risk(risk::RiskKernelConfig cfg,
    std::span<const risk::AccountRiskConfig> accounts, std::span<const risk::ClientRiskConfig> clients,
    std::span<const InstrumentId> restricted) {
    if (account_risk_ || impl_->state_generation != 1 || impl_->recovery_only ||
        cfg.risk_generation != impl_->configured_risk_generation) {
        throw std::invalid_argument("account risk requires a matching, unused forwarding owner");
    }
    account_risk_ = std::make_unique<AccountRisk>(cfg, accounts, clients, restricted);
    impl_->account_limits = &account_risk_->kernel;
    return account_risk_->kernel;
}

risk::RiskKernel* RouteKernel::account_risk() noexcept {
    return account_risk_ ? &account_risk_->kernel : nullptr;
}

namespace {

void require_checkpoint(bool condition) {
    if (!condition) throw std::runtime_error("invalid RouteKernel checkpoint");
}

class KernelImageWriter {
public:
    static constexpr bool reading = false;
    std::vector<std::byte>* destination{};
    std::size_t count{};

    template <class T>
    void scalar(const T& value) {
        if constexpr (requires { value.value(); }) scalar(value.value());
        else if constexpr (requires { value.units; }) scalar(value.units);
        else {
            std::array<std::byte, 8> buffer;
            support::put_be64(buffer.data(), static_cast<std::uint64_t>(value));
            bytes(buffer);
        }
    }

    template <class... T> void operator()(const T&... values) { (scalar(values), ...); }
    void bytes(std::span<const std::byte> data) {
        if (destination) {
            if (data.size() > destination->capacity() - destination->size())
                throw std::length_error("RouteKernel checkpoint exceeds reserved storage");
            destination->insert(destination->end(), data.begin(), data.end());
        }
        count += data.size();
    }
};

class KernelImageReader {
public:
    static constexpr bool reading = true;
    support::SpanReader input;

    template <class T>
    void scalar(T& value) {
        if constexpr (requires { value.value(); }) {
            typename T::representation_type raw{};
            scalar(raw);
            value = T{raw};
        } else if constexpr (requires { value.units; }) {
            scalar(value.units);
        } else if constexpr (std::is_enum_v<T>) {
            std::underlying_type_t<T> raw{};
            scalar(raw);
            value = static_cast<T>(raw);
        } else {
            std::uint64_t raw{};
            require_checkpoint(input.u64(raw));
            if constexpr (std::is_same_v<T, bool>) {
                require_checkpoint(raw <= 1U);
                value = raw != 0;
            } else if constexpr (std::is_signed_v<T>) {
                static_assert(sizeof(T) == sizeof(raw));
                value = std::bit_cast<T>(raw);
            } else {
                require_checkpoint(raw <= std::numeric_limits<T>::max());
                value = static_cast<T>(raw);
            }
        }
    }

    template <class... T> void operator()(T&... values) { (scalar(values), ...); }
    void bytes(std::span<std::byte> data) {
        std::span<const std::byte> encoded;
        require_checkpoint(input.bytes(data.size(), encoded));
        std::copy(encoded.begin(), encoded.end(), data.begin());
    }
};

template <class Archive, class Identity>
void image_identity(Archive& ar, Identity& id) {
    ar(id.size);
    require_checkpoint(id.size <= id.bytes.size());
    ar.bytes(std::span{id.bytes}.first(id.size));
    if constexpr (Archive::reading) std::fill(id.bytes.begin() + id.size, id.bytes.end(), std::byte{});
}

template <class Archive, class Ratio>
void image_conversion(Archive& ar, Ratio& ratio) {
    auto n = ratio.numerator();
    auto d = ratio.denominator();
    ar(n, d);
    if constexpr (Archive::reading) {
        const auto restored = RationalConversion::create(n, d);
        require_checkpoint(restored && restored->numerator() == n && restored->denominator() == d);
        ratio = *restored;
    }
}

template <class Archive, class Order>
void image_order(Archive& ar, Order& order) {
    ar(order.id, order.instrument, order.side, order.intent, order.quantity, order.limit_price);
    require_checkpoint(valid_side(order.side) && valid_intent(order.intent));
}

template <class Archive, class Parent>
void image_live_parent(Archive& ar, Parent& p) {
    image_order(ar, p.original);
    image_order(ar, p.current);
    ar(p.revision, p.requested_total, p.filled, p.remainder, p.state);
    require_checkpoint(p.state <= ParentState::Rejected && p.filled <= p.requested_total);
    bool pending = p.pending_replace.has_value();
    ar(pending);
    if (pending) {
        if constexpr (Archive::reading) p.pending_replace.emplace();
        auto& replacement = *p.pending_replace;
        ar(replacement.id, replacement.new_total_quantity, replacement.new_limit_price);
        require_checkpoint(replacement.id == p.original.id);
    }
}

template <class Archive, class Row>
void image_parent(Archive& ar, Row& row) {
    ar(row.parent, row.instrument_index, row.child_count, row.released_count);
    image_live_parent(ar, row.live);
}

template <class Archive, class Child>
void image_child(Archive& ar, Child& c) {
    ar(c.child, c.parent, c.parent_revision, c.venue, c.venue_session_id,
       c.venue_session_epoch, c.dispatch_attempt_id, c.last_dispatch_attempt_id);
    image_identity(ar, c.wire_identity);
    image_identity(ar, c.cancel_wire);
    ar(c.ordered, c.venue_ordered, c.filled, c.quantity, c.limit_price, c.venue_limit_price);
    image_conversion(ar, c.price_conversion);
    image_conversion(ar, c.quantity_conversion);
    ar(c.state, c.dispatch_pending, c.dispatch_kind, c.has_dispatched,
       c.cancel_attempt_ordinal, c.settled_new_attempt_id, c.settled_cancel_attempt_id,
       c.venue_acknowledged);
    require_checkpoint(c.state <= ChildState::Ambiguous &&
                       c.dispatch_kind <= adapters::DispatchAttemptKind::Cancel &&
                       c.child && c.venue && c.wire_identity.size != 0 && c.filled <= c.ordered);
}

template <class Archive, class Child>
void image_reservation(Archive& ar, Child& c) {
    image_child(ar, c);
    ar(c.ownership_generation, c.venue_index, c.tx_credit_generation, c.throttle_generation,
       c.normal_tx_credit_delta, c.cancel_tx_credit_delta, c.throttle_credit_delta,
       c.released, c.recovered, c.reconciled, c.cancel_pending, c.cancel_queued,
       c.pending_client_request_id, c.pending_client_sequence, c.pending_client_session_epoch,
       c.pending_cancel_attempt_id, c.pending_reports,
       c.reserved_ack_credits, c.reserved_fill_credits, c.reserved_terminal_credits);
    require_checkpoint(c.reserved_ack_credits <= 1U && c.reserved_terminal_credits <= 1U &&
                       c.reserved_fill_credits <= c.venue_ordered.units);
}

template <class Archive, class Execution>
void image_execution(Archive& ar, Execution& e) {
    ar(e.venue, e.epoch, e.id_size);
    require_checkpoint(e.venue && e.id_size != 0 && e.id_size <= e.id.size());
    auto id = std::span{e.id}.first(e.id_size);
    if constexpr (Archive::reading) ar.bytes(std::as_writable_bytes(id));
    else ar.bytes(std::as_bytes(id));
    ar(e.child, e.kind, e.status, e.cumulative, e.last, e.price, e.pending);
    require_checkpoint(e.kind <= adapters::ExecutionKind::CancelRejected &&
                       e.status <= adapters::NormalizedOrderStatus::Rejected);
}

template <class Archive, class Venue>
void image_venue(Archive& ar, Venue& venue) {
    ar(venue.tx_credit_generation, venue.throttle_generation, venue.reported_normal_tx_credits,
       venue.reported_cancel_tx_credits, venue.reported_throttle_credits,
       venue.reserved_normal_tx_credits, venue.reserved_cancel_tx_credits,
       venue.reserved_throttle_credits);
}

// Risk import validates the static account/client identities, permissions,
// token-bucket bounds and parent/dedupe relationships of the signed setup.
template <class Archive, class Setup>
void image_account_risk(Archive& ar, Setup& setup, risk::RiskKernel& kernel) {
    auto state = kernel.recovery_kernel_state();
    bool recovering = kernel.recovery_only();
    ar(state.risk_generation, state.configuration_generation, state.kernel_state_generation,
       state.last_committed_monotonic_time_ns, state.kill_switch, recovering);
    auto counts = kernel.export_recovery_snapshot({}, {}, {}, {});
    ar(counts.account_count, counts.client_count, counts.active_parent_count, counts.dedupe_count);
    require_checkpoint(counts.account_count == setup.accounts.size() &&
        counts.client_count == setup.clients.size() &&
        counts.active_parent_count <= setup.config.active_parent_capacity &&
        counts.dedupe_count <= setup.config.dedupe_capacity);
    auto accounts = std::span{setup.snapshot_accounts}.first(counts.account_count);
    auto clients = std::span{setup.snapshot_clients}.first(counts.client_count);
    auto parents = std::span{setup.snapshot_parents}.first(counts.active_parent_count);
    auto requests = std::span{setup.snapshot_requests}.first(counts.dedupe_count);
    if constexpr (!Archive::reading) {
        require_checkpoint(kernel.export_recovery_snapshot(accounts, clients, parents, requests).exported());
    }
    for (auto& a : accounts) ar(a.account_id, a.open_quantity, a.open_notional, a.open_orders);
    for (auto& c : clients) {
        ar(c.client_id, c.account_id, c.open_quantity, c.open_notional, c.open_orders,
           c.normal_tokens, c.cancel_tokens, c.normal_refill_time_ns, c.cancel_refill_time_ns);
    }
    for (auto& p : parents) {
        ar(p.parent_order_id, p.client_id, p.account_id, p.instrument,
           p.remaining_quantity, p.remaining_notional, p.limit_price);
    }
    for (auto& r : requests) {
        ar(r.client_id, r.request_id, r.command_fingerprint, r.verdict,
           r.reservation_quantity, r.reservation_notional);
    }
    if constexpr (Archive::reading) {
        require_checkpoint(kernel.recovery_only() || kernel.begin_recovery());
        require_checkpoint(kernel.import_recovery_snapshot(state, accounts, clients, parents, requests) ==
                           risk::RiskRecoveryImportStatus::Imported);
        if (!recovering) require_checkpoint(kernel.complete_recovery());
    }
}

template <class Rows, class Occupied, class Write>
void save_slots(KernelImageWriter& image, const Rows& rows, Occupied occupied, Write write) {
    image(rows.size(), std::count_if(rows.begin(), rows.end(), occupied));
    for (std::size_t index = 0; index < rows.size(); ++index) {
        if (occupied(rows[index])) {
            image(index);
            write(rows[index]);
        }
    }
}

template <class Rows, class Read>
void load_slots(KernelImageReader& image, Rows& rows, Read read) {
    std::size_t capacity{}, count{}, next{};
    image(capacity, count);
    require_checkpoint(capacity == rows.size() && count <= capacity);
    std::fill(rows.begin(), rows.end(), typename Rows::value_type{});
    for (std::size_t i = 0; i < count; ++i) {
        std::size_t index{};
        image(index);
        require_checkpoint(index >= next && index < capacity);
        read(rows[index], index);
        next = index + 1U;
    }
}

} // namespace

template <class Kernel, class Setup>
void write_kernel_image(KernelImageWriter& image, const Kernel& k, Setup* account) {
    image(0x5358524bU, 2U, k.candidate_generation, k.configured_risk_generation,
          k.state_generation, k.next_child_order_id, k.next_dispatch_attempt_id, k.last_started_attempt,
          k.kill_switch, k.routing_enabled, k.recovery_only, k.venues.size());
    for (const auto& venue : k.venues) {
        image(venue.limit.venue);
        image_venue(image, venue);
    }
    save_slots(image, k.parents, [](const auto& row) { return row.state != Kernel::ParentSlotState::Empty; },
        [&](const auto& row) {
            image(row.state);
            if (row.state == Kernel::ParentSlotState::Tombstone) return;
            image_parent(image, row);
            for (std::size_t i = 0; i < row.child_count; ++i) image_reservation(image, row.children[i]);
        });
    image(k.archived.size());
    for (const auto& child : k.archived) image_child(image, child);
    image(k.completed.size());
    for (const auto& parent : k.completed) image_live_parent(image, parent);
    save_slots(image, k.executions, [](const auto& e) { return bool(e.venue); },
        [&](const auto& e) { image_execution(image, e); });
    image(account != nullptr);
    if (account) image_account_risk(image, *account, account->kernel);

}

std::vector<std::byte> RouteKernel::save_state() const {
    KernelImageWriter measure;
    write_kernel_image(measure, *impl_, account_risk_.get());
    std::vector<std::byte> result;
    result.reserve(measure.count);
    save_state_into(result);
    return result;
}

void RouteKernel::save_state_into(std::vector<std::byte>& destination) const {
    const auto offset = destination.size();
    KernelImageWriter image{&destination};
    try {
        write_kernel_image(image, *impl_, account_risk_.get());
    } catch (...) {
        destination.resize(offset);
        throw;
    }
}

std::size_t RouteKernel::maximum_saved_state_size() const {
    // All scalars in the image are 64 bits. Identity payloads retain only their used bytes.
    constexpr auto scalar = sizeof(std::uint64_t);
    constexpr auto child = 30 * scalar + 2 * InlineWireIdentity{}.bytes.size();
    constexpr auto active_child = child + 22 * scalar;
    constexpr auto parent = 21 * scalar;
    constexpr auto active_parent = parent + 6 * scalar + kMaximumCandidatesPerInstrument * active_child;
    constexpr auto execution = 11 * scalar + Impl::Execution{}.id.size();
    auto size = 20 * scalar + impl_->venues.size() * 9 * scalar +
        impl_->parents.size() * active_parent + impl_->archived.capacity() * child +
        impl_->completed.capacity() * parent + impl_->executions.size() * execution;
    if (account_risk_) {
        const auto& setup = *account_risk_;
        size += scalar * (10 + 4 * setup.accounts.size() + 9 * setup.clients.size() +
            7 * setup.config.active_parent_capacity + 6 * setup.config.dedupe_capacity);
    }
    return size;
}

template<class Kernel, class Setup>
static void read_kernel_image(Kernel& k, std::span<const std::byte> bytes, Setup* setup, risk::RiskKernel* account) {
    KernelImageReader image{support::SpanReader{bytes}};
    std::uint64_t magic{}, version{}, candidates{}, limits{};
    std::size_t venue_count{};
    image(magic, version, candidates, limits, k.state_generation, k.next_child_order_id,
          k.next_dispatch_attempt_id, k.last_started_attempt, k.kill_switch, k.routing_enabled, k.recovery_only, venue_count);
    require_checkpoint(magic == 0x5358524bU && version == 2 && candidates == k.candidate_generation &&
        limits == k.configured_risk_generation && k.state_generation && k.next_child_order_id &&
        k.last_started_attempt < k.next_dispatch_attempt_id && venue_count == k.venues.size());
    for (auto& venue : k.venues) {
        VenueId id;
        image(id);
        require_checkpoint(id == venue.limit.venue);
        image_venue(image, venue);
        venue.outstanding = Quantity{};
    }
    for (auto& instrument : k.instruments) {
        instrument.outstanding = Quantity{};
        instrument.open_children = instrument.open_parents = 0;
    }
    k.active_parents = k.unreconciled_children = 0;
    k.occupied_execution_keys = k.reserved_execution_keys = 0;
    k.reset_identities();
    k.child_index.clear();
    k.wire_identity_index.clear();
    load_slots(image, k.parents, [&](auto& row, std::size_t slot) {
        image(row.state);
        if (row.state == Kernel::ParentSlotState::Tombstone) return;
        require_checkpoint(row.state == Kernel::ParentSlotState::Occupied);
        image_parent(image, row);
        require_checkpoint(row.parent && row.instrument_index < k.instruments.size() &&
                           row.child_count <= row.children.size() && row.released_count <= row.child_count);
        auto& instrument = k.instruments[row.instrument_index];
        std::size_t released{};
        for (std::size_t i = 0; i < row.child_count; ++i) {
            auto& c = row.children[i];
            image_reservation(image, c);
            require_checkpoint(c.venue_index < k.venues.size() && k.venues[c.venue_index].limit.venue == c.venue &&
                               c.child.value() < k.next_child_order_id);
            c.wire_identity_key = make_wire_identity_key(c.venue, c.venue_session_id, c.venue_session_epoch, c.wire_identity);
            require_checkpoint(k.remember_identities(c));
            if (c.released) { ++released; continue; }
            const auto location = slot * kMaximumCandidatesPerInstrument + i;
            require_checkpoint(k.child_index.insert(c.child, location) && k.wire_identity_index.insert(c.wire_identity_key, location));
            auto& venue = k.venues[c.venue_index];
            const auto iq = checked_add(instrument.outstanding, c.quantity);
            const auto vq = checked_add(venue.outstanding, c.quantity);
            require_checkpoint(iq && vq);
            instrument.outstanding = *iq;
            venue.outstanding = *vq;
            ++instrument.open_children;
            require_checkpoint(c.total_reserved_credits() <= k.executions.size() - k.reserved_execution_keys);
            k.reserved_execution_keys += c.total_reserved_credits();
            if (c.recovered && !c.reconciled) ++k.unreconciled_children;
        }
        require_checkpoint(released == row.released_count);
        if (released < row.child_count) { ++instrument.open_parents; ++k.active_parents; }
    });
    for (std::size_t i = 0; i < k.parents.size(); ++i) {
        const auto& row = k.parents[i];
        if (row.state == Kernel::ParentSlotState::Occupied) require_checkpoint(k.parent_slot(row.parent) == i);
    }
    std::size_t archived{};
    image(archived);
    require_checkpoint(archived <= k.archived.capacity());
    k.archived.resize(archived);
    for (auto& c : k.archived) {
        image_child(image, c);
        require_checkpoint(k.remember_identities(c));
    }
    std::size_t completed{};
    image(completed);
    require_checkpoint(completed <= k.completed.capacity());
    k.completed.resize(completed);
    k.completed_index.clear();
    for (std::size_t i = 0; i < completed; ++i) {
        auto& p = k.completed[i];
        image_live_parent(image, p);
        require_checkpoint(p.original.id && p.current.id == p.original.id &&
            (p.state == ParentState::Canceled || p.state == ParentState::Filled || p.state == ParentState::Rejected) &&
            k.parent_slot(p.original.id) == kInvalidIndex && k.completed_index.insert(p.original.id, i));
    }
    load_slots(image, k.executions, [&](auto& e, std::size_t) {
        image_execution(image, e);
        ++k.occupied_execution_keys;
    });
    require_checkpoint(k.occupied_execution_keys <= k.executions.size() - k.reserved_execution_keys);
    bool has_account_risk{};
    image(has_account_risk);
    require_checkpoint(has_account_risk == bool(account));
    if (account) image_account_risk(image, *setup, *account);
    require_checkpoint(image.input.remaining() == 0);
}

void RouteKernel::restore_state(std::span<const std::byte> bytes) {
    // A cold external image must pass validation in isolation. Preserve
    // startup retention capacities when copying vectors with fewer live rows.
    auto next = std::make_unique<Impl>(*impl_);
    next->archived.reserve(impl_->archived.capacity());
    next->completed.reserve(impl_->completed.capacity());
    std::optional<risk::RiskKernel> staged_risk;
    if (account_risk_) {
        auto& setup = *account_risk_;
        staged_risk.emplace(setup.config, setup.accounts, setup.clients, setup.restricted);
    }
    read_kernel_image(*next, bytes, account_risk_.get(), staged_risk ? &*staged_risk : nullptr);
    if (staged_risk) account_risk_->kernel = std::move(*staged_risk);
    impl_.swap(next);
}

void RouteKernel::restore_committed_state(std::span<const std::byte> bytes) {
    const auto refusals = impl_->execution_capacity_refusals;
    if (account_risk_) account_risk_->kernel.begin_trusted_restore();
    read_kernel_image(*impl_, bytes, account_risk_.get(), account_risk());
    impl_->execution_capacity_refusals = refusals;
}

void RouteKernel::resume_recovery() noexcept {
    auto& k = *impl_;
    k.routing_enabled = false;
    k.recovery_only = true;
    k.unreconciled_children = 0;
    for (auto& row : k.parents) {
        if (row.state != Impl::ParentSlotState::Occupied) continue;
        for (std::size_t i = 0; i < row.child_count; ++i) {
            auto& c = row.children[i];
            if (c.released) continue;
            c.recovered = true;
            c.reconciled = false;
            c.cancel_queued = false;
            ++k.unreconciled_children;
            if (c.dispatch_pending || c.state == ChildState::DispatchStarted ||
                c.state == ChildState::PendingAcknowledgement || c.state == ChildState::Ambiguous) {
                c.state = ChildState::Ambiguous;
                row.live.state = ParentState::Suspended;
            }
        }
    }
}
