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
qualification. See [the appliance implementation](docs/APPLIANCE_IMPLEMENTATION.md)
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

| Plane | Implemented responsibility |
| --- | --- |
| Management | Strict configuration, `RouteRib`, immutable compiled candidate tables, venue administration, kill switch, and hard risk limits. |
| Control | Per-venue feed health and owned `BookView` generations, FIX-session readiness/epochs, and bounded normal and cancel egress classes. |
| Forwarding | `RouteKernel` selects children, accounts for executions and retains the original venue, session and wire identity for cancels. `SorRuntime` commits ownership before returning an outbound effect. |
| Adapters | Neutral `sorx::md::FeedEngine`, native MockX UDP/GLIMPSE market-data session, MockX FIX 4.4 profile, optional QuickFIX session, and one concrete per-venue runtime. Protocol and wire types are prohibited from the core by a test gate. |
| Appliance foundation | RouteKernel owns parent, child and risk state. Each instrument explicitly selects price/priority or adaptive routing. An unassigned instrument rejects new orders before child creation. The embedded runtime commits dispatch authorization before releasing a frame and recovers original identities from the journal. The repository also includes the A/B feed path, SOBP v1, FIX 4.4 translation, native OUCH/BOE codecs, recorder and management components. |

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
  unchanged across retries and recovery.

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
commands are still built. The appliance commands support
`--help`, `--version`, and offline validation of a strict v1 YAML file. For
example, from the Windows build above, run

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

The [MockX exchange fixture](tests/exchange_mockx/README.md) runs an A-only
round trip, a protected IOC across A and B, and withdrawal and fresh snapshot
recovery after a dropped MoldUDP64 message. Each run captures the exchange's
FIX traffic and depth snapshots, reconciles the final SORX parent, children
and open risk, and tears down its Compose project.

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

The embedded constructor also accepts an exclusively owned recorder. Each commit
includes a recovery base or a checksummed delta. Together they preserve original
identities, partial fills, reservations, pending replacements and execution
deduplication. On the bounded recorder each queued new child holds space for
dispatch authorization. Cancel and reconciliation traffic have reserved capacity.
Recovery tests reopen committed file and FRAM bytes after an ambiguous send.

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
