# SORX

[Browse the SORX wiki](https://github.com/lehajamb/sorx/wiki) for build and integration guides, routing and recovery contracts, and appliance implementation boundaries.

SORX is a C++20 smart order router. Applications embed `SorRuntime`, which
journals commands and venue events and dispatches committed effects. A single
startup-sized `RouteKernel` owns route decisions, parents, children and their
outstanding exposure. The exchange runner connects one native market-data
session and one QuickFIX order-entry session per venue.

The default build includes the portable libraries, appliance commands and
acceptance tests. Exchange-backed tests require QuickFIX and Docker. Bare-metal
latency, power-fail persistence and venue certification require target
qualification. See [the appliance implementation](docs/APPLIANCE_IMPLEMENTATION.md),
[the Verdin software performance baseline](docs/VERDIN_PERFORMANCE_BASELINE.md),
and [hardware qualification](docs/HARDWARE_QUALIFICATION.md).

## Interactive visual guide

Read the [published SORX documentation](https://lehajamb.github.io/sorx/).
GitHub Pages publishes the guide from `doc` whenever it changes on `main`.

Open [`doc/index.html`](doc/index.html) directly in a browser to explore how
SORX splits a 10-share order across venues, combines configured limits with
live liquidity, and accounts for fills, cancellations, and uncertain outcomes.
The guide separates current routing capabilities from broader adaptive SOR
features, with architecture and source details available on demand. The
guide is plain HTML/CSS/JavaScript and requires no build step; Google Fonts
are optional and system fallbacks keep it readable offline.

To serve it from the repository root instead:

```powershell
python -m http.server 8000 --bind 127.0.0.1 --directory .
```

Then open `http://127.0.0.1:8000/doc/`.

## Architecture and contracts

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/readme/architecture_planes_dark.svg">
  <img src="docs/img/readme/architecture_planes_light.svg" width="860" alt="SORX three-plane router architecture, SorRuntime coordinator, protocol adapters, and MockX venues">
</picture>

| Plane / boundary | Implemented responsibility |
| --- | --- |
| Management | Strict `sorx_version: 1` YAML configuration and canonical SHA-256 route-critical digest (`ConfigurationLoader`), `RouteRib`, immutable compiled `CandidateTable` generations (`FibCompiler`), venue administration, kill switch, and generation-pinned hard risk (`RiskKernel`) and adaptive policy (`AdaptivePolicy`) inputs. |
| Control | Per-venue feed continuity/freshness (`sorx::md::FeedEngine`, two-phase A/B `FeedArbiter`, `FixedL3Book`) and owned `BookView` generations, FIX-session readiness/epochs, immutable per-venue adjacency views (`MockXVenueRuntime`), and bounded normal versus reserved cancel/reconciliation egress and durability lanes (with `O(1)` allocation-free control-event and startup rollbacks under normal-lane saturation). |
| Forwarding | Protocol- and clock-free `RouteKernel` and `EmbeddedForwarder` evaluate quote freshness against coordinator-stamped monotonic `CoreEvent::observation_time_ns`, require explicit per-instrument `price_priority` or `adaptive` assignment (`AlgorithmUnassigned` creates zero children), reserve non-evicting `(venue, epoch, ExecID)` dedupe credits (`venue_ordered + 2` over a `2x` physical probe-slack table), and own all parent, child, fill, cancel, replace, ambiguity, and risk transitions. `SorRuntime` commits synchronous journal/FRAM batches before releasing any outbound effect. |
| Adapters | Northbound fixed big-endian SOBP v1 (`sobp_v1`) and single-use verified-logon `SessionAuthenticator` (`session_auth`), native MockX ITCH/MoldUDP64 and SoupBinTCP/GLIMPSE market-data session (`MockXMdAdapter`, `MockXMdSession`), southbound `MockXFix44Profile` / `MockXFix44WireIdentityFactory`, and optional `QuickFixSessionAdapter` plus concrete per-venue `MockXVenueRuntime`. Protocol, socket, thread, and host-clock symbols are prohibited from `sorx_core` by `sorx_core_protocol_boundary`. |

The active CMake build exports four cohesive static library targets plus two
appliance CLI executables:

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/readme/cmake_targets_dark.svg">
  <img src="docs/img/readme/cmake_targets_light.svg" width="860" alt="SORX four-target CMake dependency graph and plane responsibilities">
</picture>

| Target (`sorx::*` export) | Active scope |
| --- | --- |
| `sorx_core` (`sorx::core`) | Self-contained deterministic router core (`RouteRib`, `FibCompiler`, `RouteKernel`, `EmbeddedForwarder`, `AdaptivePolicy`, `RiskKernel`, `FixedL3Book`, `FeedArbiter`, `CoreEventTranscriptCodec`, and `support/{endian_io,crc32c,sha256}`) with zero external link dependencies (`sorx_core_protocol_boundary`). |
| `sorx_runtime` (`sorx::runtime`) | `SorRuntime` coordinator, strict v1 YAML loader, cross-process `ExclusiveFileLock`, `Journal` / `TransitionJournal` / `IncrementalStateTracker` (`"SRD2"` `O(Δ)` deltas and lazy `"SBP2"` packed recovery bases), synchronous `ICommitLog` (`RingFramCommitLog`, `FileCommitLog`, `InMemoryCommitLog`), `DispatchPipeline`, `CancelPipeline`, `RecoveryLedger`, neutral `md::FeedEngine`, lock-free `telemetry::SnapshotPublisher`, and offline `--check-config` CLI validation (`sorxd`, `sorxctl`). |
| `sorx_adapters` (`sorx::adapters`) | Northbound SOBP v1 (`sobp_v1`, `SessionAuthenticator`, pre-allocated `SobpIngressServer`, and `SobpClient`), loopback-only `SRXM` v1 management IPC (`ManagementServer`, `ManagementClient` for `#18`), portable host affinity/busy-poll tuning (`host_tuning`), live `SorDaemon` orchestrator (`sorxd --config`), southbound `MockXFix44Profile` and `MockXFix44WireIdentityFactory`, and native `MockXMdAdapter` / `MockXMdSession`. |
| `sorx_quickfix` (`sorx::quickfix`) | Optional (`-DSORX_ENABLE_QUICKFIX=ON`): `QuickFixSessionAdapter` (`FileStoreFactory` sequence/message persistence), concrete per-venue `MockXVenueRuntime`, and `make_quickfix_daemon_venue_factory()` for live `sorxd` FIX 4.4 order entry (plus `sorx_exchange_runner` and `sorx_exchange_daemon_client` when `BUILD_TESTING=ON`). |

Experimental uncertified Nasdaq OUCH 5.0/Soup and Cboe EDGX BOE venue codecs,
standalone Nasdaq ITCH 5.0 and Cboe EDGX PITCH decoders, the fixed-buffer
northbound FIX 4.4 translator, the segmented Tier-0/Tier-1 Audit collector and
transport protobufs, the HA witness/lease gate, and TPM/PCR + PLP-NVMe Platform
readiness stubs were archived out of `main` onto tag
[`v0.2.0-experimental-archive`](https://github.com/lehajamb/sorx/tree/v0.2.0-experimental-archive) (`#7`).
The software `DurableEffectPermit` ceremony and legacy INI/`DeviceConfigV2`
loaders were superseded by `< 100 µs` synchronous `ICommitLog` commit-before-TX
(`#11`) and strict v1 YAML (`#12`).

The principal behavioral contracts are:

- Prices and quantities are exact integers. Every configured venue conversion
  must be exact; floating-point routing arithmetic is not used.
- Aggressive orders are protected IOC orders. Allocation is a deterministic
  price/depth sweep with stable venue tie-breaking, configured venue/count
  caps, and at most one child per selected venue.
- Passive GTC orders must be non-marketable and route to one deterministically
  selected venue. Replace is cancel, terminal accounting, then reroute of a new
  parent revision.
- The coordinator is the sole owner of parent, child, fill, reservation,
  cancel, replace, and recovery state. Every input receives a monotonic core
  ingress sequence.
- Coordinator ingress stamps a monotonic `CoreEvent::observation_time_ns` once
  per event (`#37`); `sorx_core` performs zero host clock reads so
  finite-quote-age evaluation and `CoreEventTranscriptCodec` v4 replay remain
  byte-for-byte deterministic.
- A successful `CommandReceipt` means validation, ingress sequencing, and a
  durable journal commit completed. Venue acknowledgements and outcomes remain
  asynchronous.
- Once dispatch can no longer be proved absent, quantity is never routed
  elsewhere. An unresolved child becomes `AMBIGUOUS`; its reservation remains
  held and its parent remains suspended.
- Cancels use the child's recorded venue/session mapping and reserved cancel
  capacity. They do not perform a fresh route lookup and are not blocked by a
  failed market-data feed.
- Decisions pin the exact FIB, risk, adjacency, and book generations used.
  SORX does not claim an atomic cross-venue market snapshot.
- Production construction requires a profile-owned `WireIdentityFactory`. New
  and cancel `ClOrdID` values are generated before durable `ChildPrepared`,
  validated against the route-critical profile/session identity, and reused
  unchanged across retries and recovery (with distinct cancel attempt ordinals
  after a `CancelRejected` report).
- Execution deduplication keys `(venue, session_epoch, ExecID)` live in a
  non-evicting open-addressed table physically sized to `2 * capacities.executions`
  (`<= 0.50` load factor) beneath a logical capacity of `capacities.executions`
  (`#35`, `#36`). Each planned child reserves `venue_ordered + 2` logical
  `ExecID` credits (`1` working ack + `venue_ordered` worst-case `1`-lot fills
  in exact venue quantity units + `1` terminal report); unused credits release
  on terminal accounting, while occupied `(venue, epoch, ExecID)` slots remain
  non-evicting until durable per-`(venue, session_epoch)` inbound session replay
  watermarks exist.

The original reference design and acceptance contract is in
[`docs/SORX_TARGET_ARCHITECTURE.md`](docs/SORX_TARGET_ARCHITECTURE.md). The
appliance implementation boundary is tracked separately so portable test
backends cannot be mistaken for hardware qualification evidence.

## Build requirements

- CMake 3.20 or newer.
- A C++20 compiler. The project is continuously intended for current MSVC,
  GCC, and Clang.
- Threads, supplied by the platform toolchain.
- QuickFIX C++ only when `SORX_ENABLE_QUICKFIX=ON`.

All SORX targets compile with warnings as errors: `/W4 /WX /permissive-` on
MSVC and `-Wall -Wextra -Wpedantic -Werror` elsewhere.

### Default build

From the repository root, configure the project and run the test suite. The
default build includes the SORX libraries, `sorxd`, `sorxctl`, and the in-process integration tests.

On Windows with Visual Studio

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

On Linux with a single-config generator

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Use `-DBUILD_TESTING=OFF` at configure time to omit the tests. Both appliance
commands are still built. Both `sorxd` and `sorxctl` support `--help`,
`--version`, and offline `--check-config` validation of a strict v1 YAML file;
`sorxd --config <path> [--ready-file <path>]` launches the live router daemon
(binding northbound TCP SOBP v1 order ingress on `daemon.ingress_listen` and
optional loopback-only `SRXM` v1 management IPC on `daemon.management_listen`;
live `sorxctl` inspection and administrative subcommands against that endpoint
are tracked in `#18`). For example, from the Windows build above, run

```powershell
.\build\Release\sorxctl.exe --check-config configs\appliance\sorx-verdin.yaml
```

### Optional QuickFIX adapter

Install a C++20-compatible QuickFIX library, such as the v1.16.0 release used
by CI. Configure SORX with `-DSORX_ENABLE_QUICKFIX=ON` and pass the install
prefix through `CMAKE_PREFIX_PATH`. This adds the adapter and, when testing is
enabled, its session and store-recovery tests. For example, on Linux, run

```bash
cmake -S . -B build/quickfix -DCMAKE_BUILD_TYPE=Release -DSORX_ENABLE_QUICKFIX=ON -DCMAKE_PREFIX_PATH=/path/to/quickfix-prefix
cmake --build build/quickfix --parallel
ctest --test-dir build/quickfix --output-on-failure
```

On Windows the full-acceptance preset below takes the prefix from
`SORX_QUICKFIX_PREFIX`. The CMake find module also accepts `QUICKFIX_ROOT`.

### MSVC presets

The checked-in presets use Visual Studio 18 2026 and x64. The full preset maps
`SORX_QUICKFIX_PREFIX` to both `CMAKE_PREFIX_PATH` and the module fallback
`QUICKFIX_ROOT`.

```powershell
cmake --preset msvc-dependency-free
cmake --build --preset msvc-dependency-free-build
ctest --preset msvc-dependency-free-test

$env:SORX_QUICKFIX_PREFIX = 'C:\path\to\quickfix-prefix'
cmake --preset msvc-full-acceptance
cmake --build --preset msvc-full-acceptance-build
ctest --preset msvc-full-acceptance-test
```

## Strict configuration

Set `sorx_version: 1` in the YAML configuration. The loader validates the
instrument, venue, and route tables, rejects unknown or duplicate keys, and
checks references, limits, and exact conversion ratios.

The validated configuration produces a canonical SHA-256 route-critical hash.
It covers schema/account identity, instruments and risk limits, venue/session
and dictionary identities, capacities, routes, exact conversion ratios,
capabilities, limits, and deterministic priorities. Credential references are
operational locators and are deliberately excluded. The journal stores the
hash, schema, and account context and refuses incompatible recovery.

[`configs/multi_mockx/sorx.yaml`](configs/multi_mockx/sorx.yaml) is the complete
strict two-venue configuration example used by the acceptance tests.

## Exchange-backed verification

The [MockX exchange fixture](tests/exchange_mockx/README.md) verifies both the
embedded `SorRuntime` runner (`run.py`) and the live `sorxd` daemon process
(`run_daemon.py`, submitting northbound TCP SOBP v1 orders/cancels over
`daemon.ingress_listen` while inspecting readiness, books, and durable state
over loopback `daemon.management_listen`). It runs an A-only round trip, a
protected IOC across A and B (including forced `A-first` and `B-first`
terminal-report orderings), withdrawal and fresh snapshot recovery after a
dropped MoldUDP64 message, and a live `sorxd` passive-cancel, orderly-shutdown,
and process-restart lifecycle case. Each run captures the exchange's FIX
traffic and depth snapshots, reconciles the final SORX parent, children and
open risk, and tears down its Compose project. Preserved pre- and
post-cutover Dockerized MockX transcripts, books, reconciliations, and the
exchange round-trip illustration live on tag
[`mockx-verdin-cutover-evidence`](https://github.com/lehajamb/sorx/tree/mockx-verdin-cutover-evidence) (`#34`).

## Production venue sessions

`MockXVenueRuntime` is the concrete first-release owner instantiated once per
configured venue. It composes the native UDP/GLIMPSE market-data session and a
single resolved QuickFIX session, publishes immutable adjacency snapshots,
bridges callbacks through bounded queues, drains cancel/risk-off egress before
new traffic, and keeps `SorRuntime` recovery-only until feed, session, and
accounting readiness agree. Market-data callback loss withdraws health
immediately. Because MockX has no order-status query in this release, recovery
classifies only a durable `Prepared` child as definitely unsent; every other
nonterminal child remains unresolved with its reservation held until external
reconciliation.

The real QuickFIX store test persists sender/target sequence numbers and a
message through `FileStoreFactory`, destroys and reopens the store, then proves
the production adapter observes the restored values before logon. Missing or
unusable `FileStorePath` settings fail closed.

## Persistence and recovery semantics

Journal and checkpoint encoders write canonical big-endian fields. The journal has a checksummed header and
checksummed logical batches with monotonic batch and record IDs. A batch is
visible only after its commit marker and an OS durable flush. Replay validates
complete batches, rejects incompatible headers or corruption in committed
history, and ignores an incomplete torn tail. A process-wide exclusive lock
prevents two owners of the same journal. Checkpoints use checksummed temporary
write, durable flush, and atomic replacement.

The embedded constructor also accepts an exclusively owned synchronous
`ICommitLog` (`RingFramCommitLog`, `FileCommitLog`, or `InMemoryCommitLog`).
Canonical `"SXRS"` v3 runtime state (`"SFWDR3"` + `"SXRK"` v2) is decomposed
into six sections (`IncrementalStateTracker` and `SegmentedRuntimeImage`):
steady-state commits emit incremental `O(Δ)` `"SRD2"` section deltas touching
only changed head words, dirty parent/execution slots, and newly appended
archived-child or completed-parent tails, while `"SBP2"` packed recovery bases
are assembled lazily on initial commit or bounded `RingFRAM` base rotation using
`O(1)` pre-computed byte bounds (`#36`; see
[`docs/VERDIN_PERFORMANCE_BASELINE.md`](docs/VERDIN_PERFORMANCE_BASELINE.md)).
Together they preserve original identities, partial fills, reservations,
pending replacements, and non-evicting `(venue, epoch, ExecID)` deduplication.
On the bounded recorder each queued new child holds space for dispatch
authorization, while `Cancel` and `Reconciliation` lanes have reserved capacity
and normal-lane saturation or startup rollbacks restore forwarding and
control-plane state in `O(1)` / `O(Δ)` with zero heap allocations (`#38`).
Recovery tests reopen committed file and FRAM bytes after an ambiguous send.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/readme/execid_credits_dark.svg">
  <img src="docs/img/readme/execid_credits_light.svg" width="860" alt="SORX non-evicting ExecID credit reservation and post-restart replay deduplication">
</picture>

Startup acquires the journal lock, validates the route-critical hash, replays
durable state and ID/session counters, restores session stores, and remains in
recovery mode. Every nonterminal child must be reconciled. Definite terminal
outcomes are accounted normally; unresolved ownership becomes `AMBIGUOUS` and
retains risk. New routing is enabled only after reconciliation is complete and
feed/accounting gates are consistent. A route-critical change with outstanding
children fails startup instead of remapping them.

## MockX facade regression and preserved baselines

SORX is a sibling of MockX. Set a portable root variable before running the
facade regression from the MockX repository:

```powershell
$env:MOCKX_ROOT = (Resolve-Path '..\mockx')
cmake -S "$env:MOCKX_ROOT\examples\cpp_market_feed" -B "$env:MOCKX_ROOT\examples\cpp_market_feed\build-sorx" -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON
cmake --build "$env:MOCKX_ROOT\examples\cpp_market_feed\build-sorx" --config Release --parallel
ctest --test-dir "$env:MOCKX_ROOT\examples\cpp_market_feed\build-sorx" -C Release --output-on-failure
```

The neutral feed extraction preserves `mockx_feed_core` as the compatibility
facade. `examples/cpp_sor` source was not changed. These commands prove that
directly and record the tracked tree identity:

```powershell
git -C "$env:MOCKX_ROOT" diff --name-only -- examples/cpp_sor
git -C "$env:MOCKX_ROOT" rev-parse HEAD:examples/cpp_sor
```

The expected diff output is empty; the discovery tree was
`88e35d7a4344b88f8890aa5005903c794b903560`.

Three known MockX baseline issues are separate from SORX:

1. A fresh build of unchanged `examples/cpp_sor/src/config.cpp` currently
   fails MSVC C2065 at lines 55 and 96 because `venue_count` is undeclared
   (with a non-fatal `getenv` deprecation warning at line 69). Reproduce it
   with:

   ```powershell
   cmake -S "$env:MOCKX_ROOT\examples\cpp_sor" -B "$env:MOCKX_ROOT\examples\cpp_sor\build-sorx" -G "Visual Studio 18 2026" -A x64 -DBUILD_TESTING=ON "-DCMAKE_PREFIX_PATH=$env:SORX_QUICKFIX_PREFIX"
   cmake --build "$env:MOCKX_ROOT\examples\cpp_sor\build-sorx" --config Release --parallel
   ```

   The freshly rebuilt `mockx_sor_core_tests` still passes 5/5, and the
   pre-existing `build-vcpkg/Release/mockx_sor_fix_tests.exe` passes 5/5.
2. The dirty MockX Docker configuration enables ITCH while an existing Python
   test expects it to be disabled.
3. A newly present `.itch.csv` fixture makes an existing sample-discovery test
   find two samples where it expects one.

Consequently the recorded full MockX Python baseline is `601 passed, 1
skipped, 2 failed`; those two failures predate and are outside the SORX change.
Re-run it from the MockX root after activating the repository's declared
Python environment:

```powershell
python -m compileall -q src tests examples
docker compose config --quiet
python -m pytest -q
```

CI runs the default build and its in-process integration tests on Linux and
Windows. A separate Linux job enables the adapter against a pinned QuickFIX
1.16.0 build.

## License

SORX is source-available under the [PolyForm Noncommercial License 1.0.0](LICENSE),
which permits free noncommercial use.

To request permission for commercial use, [open a GitHub issue](https://github.com/lehajamb/sorx/issues/new).
Opening an issue starts the request. Wait for separate written approval from the
rights holder before using SORX commercially.
