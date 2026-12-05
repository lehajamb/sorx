# Embedded Cpp API

`SorRuntime` is the C++ interface for embedding the router in a strategy process. Its coordinator sequences commands and normalized venue events. One startup-sized `RouteKernel` owns the resulting parents, children and risk reservations. Each configured MockX venue uses one `MockXVenueRuntime` for FIX order entry and native market data. The exchange fixture exercises these interfaces against Dockerized exchanges. [Fixture and commands](https://github.com/lehajamb/sorx/tree/main/tests/exchange_mockx)

Management configures the candidate venues and assigns an algorithm per instrument. `price_priority` uses protected prices and venue priority. `adaptive` requires matching policy evidence. An order for a configured instrument with no assignment returns `CommandError::AlgorithmUnassigned` and creates zero children. Venue eligibility also depends on current feed and order-entry readiness.

## Construct a runtime with profile-owned identities

Supply validated configuration and a `shared_ptr<const adapters::WireIdentityFactory>` whose immutable profile identities match the configured venues. The runtime can use its file journal or take exclusive ownership of an `ICommitLog`. When injecting a recorder backed by caller-owned storage, keep that storage alive for the lifetime of the runtime.

The helper opens a file-backed runtime for the two-venue YAML example with two price decimal places and integer quantities. The BTC-USDT exchange fixture uses four price decimal places and three quantity decimal places. [Example YAML](https://github.com/lehajamb/sorx/blob/main/configs/multi_mockx/sorx.yaml)

```cpp
#include "sorx/adapters/mockx_fix44.hpp"
#include "sorx/config.hpp"
#include "sorx/runtime.hpp"

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

std::unique_ptr<sorx::SorRuntime> open_mockx_runtime(
    const std::filesystem::path& yaml,
    const std::filesystem::path& journal) {
    auto loaded = sorx::config::ConfigurationLoader::load_yaml_file(yaml);
    if (!loaded) {
        throw std::runtime_error("invalid SORX configuration");
    }
    using namespace sorx::adapters;
    using namespace sorx::adapters::mockx;
    std::vector<MockXFix44WireIdentityBinding> bindings;
    for (const auto& venue : loaded.configuration->venues) {
        bindings.push_back({
            WireProfileIdentity{
                venue.id, venue.order_entry_profile_id,
                venue.order_entry_profile, venue.order_entry_session_identity,
                venue.dictionary_identity, venue.sender_comp_id,
                venue.target_comp_id},
            MockXFix44Config{2U, 0U, 32U, "SX"}});
    }
    auto factory = std::make_shared<MockXFix44WireIdentityFactory>(
        std::move(bindings));
    sorx::RuntimeConfiguration configuration;
    configuration.validated = std::move(*loaded.configuration);
    configuration.journal_path = journal;
    return std::make_unique<sorx::SorRuntime>(
        std::move(configuration), std::move(factory));
}
```

Link the containing target to `sorx::runtime` and `sorx::adapters`. A QuickFIX-enabled installation also exports `sorx::quickfix` for live FIX sessions. Inspect `loaded.errors` for configuration diagnostics. Choose an application-owned journal path and retain it across restarts.

Construction pins the configured profile/session/dictionary identities. Wire IDs for new and cancel intents are created before durable child preparation, validated, persisted, and reused across retries. An adapter must not invent a replacement identity after receiving an effect.

## Commands and observations

| Operation | Result and meaning |
|---|---|
| `submit(ParentOrder)` | Returns a `CommandReceipt`; a successful receipt means the command was durably accepted. |
| `cancel(ParentOrderId)` | Records cancellation intent for the existing parent's children. Completion remains asynchronous. |
| `replace(ParentReplace)` | Records a new total quantity and limit; cancels the old revision before routing its replacement. |
| `trace(ParentOrder)` | Returns current hard-risk checks, version pins, exclusions, allocations, and remainder without submitting the parent. |
| `inspect()` | Returns an owned snapshot of parents, children, generations, reservations, and routing/kill-switch state. |
| `set_venue_admin`, `set_kill_switch` | Apply sequenced, journaled administrative changes. |

The example below submits a canonical order to a ready runtime.

```cpp
#include "sorx/runtime.hpp"

sorx::CommandReceipt submit_parent(sorx::SorRuntime& runtime) {
    return runtime.submit(sorx::ParentOrder{
        sorx::ParentOrderId{1U}, sorx::InstrumentId{7U},
        sorx::Side::Buy, sorx::Quantity{10U}, sorx::Price{101},
        sorx::RoutingIntent::AggressiveIOC});
}
```

The caller must first publish valid live market/session views and complete recovery. The values above are canonical integer units for the checked-in fixture. Reusing parent ID 1 with an identical stored order reports `idempotent_replay`; a conflicting order with that ID is rejected. Use distinct IDs for distinct parent commands.

Check `receipt.accepted()` and `receipt.error`. Retain `ingress_sequence` and `journal_record_id` for correlation. Command acceptance does not guarantee an executable route: a durable route rejection can follow accepted parent validation. Follow parent reports or `inspect()` for the actual order state.

## Adapter and reporting contract

1. Publish immutable `AdapterEventPayload` values for runtime views, session state, local dispatch results, executions, timeouts, and reconciliation. Check the returned Boolean; rejection or capacity exhaustion must not be silently treated as successful publication.
2. At startup, call `auto buffer = runtime.prepare_egress(venue);` for the venue connection. Its consumer calls `runtime.poll_egress_into(buffer)` to borrow a `DispatchNewEffect` or `DispatchCancelEffect` until the next successful poll or buffer destruction. A returned effect has a durably committed dispatch attempt ID. Queue pressure can delay dispatch, and cancels have priority. The convenience overload `poll_egress(venue)` returns an owned effect and may allocate when copying its wire fields.
3. Preserve venue, session epoch, wire ID, attempt kind, and attempt ID when publishing the corresponding `LocalDispatchResult`. Local acceptance is distinct from a venue acknowledgement.
4. Normalize execution quantities into a labeled `ExecutionValueDomain`; venue-domain reports are converted once using the child's durable conversion identity before accounting.

`IParentReportSink` callbacks run on a dedicated report worker. A referenced sink must outlive the runtime or be detached with `clear_report_sink()` before destruction. Sink changes are barriers for prior reports. Monitor `report_callback_failures()`; report callbacks do not replace durable inspection/recovery state.

Startup remains recovery-only until reconciliation and accounting/market gates agree. Use `recovery_pending()`, `complete_recovery()`, and `failed()` rather than assuming construction proves readiness. See [Persistence and Recovery](https://github.com/lehajamb/sorx/wiki/Persistence-and-Recovery) and [Order Lifecycle](https://github.com/lehajamb/sorx/wiki/Order-Lifecycle).

## Source references

- [Public runtime interface](https://github.com/lehajamb/sorx/blob/main/include/sorx/runtime.hpp)
- [Core events, effects, reports and snapshots](https://github.com/lehajamb/sorx/blob/main/include/sorx/order_core.hpp)
- [Exchange runner](https://github.com/lehajamb/sorx/blob/main/tests/exchange_mockx/runner.cpp)
- [Wire-identity construction, retry and restore tests](https://github.com/lehajamb/sorx/blob/main/tests/wire_identity_tests.cpp)
