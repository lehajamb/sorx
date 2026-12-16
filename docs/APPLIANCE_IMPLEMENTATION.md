# SORX appliance implementation boundary

The embedded `SorRuntime` coordinator and the native fastpath dispatch
components share a single startup-sized forwarding owner (`RouteKernel` inside
`sorx_core`) across a four-target CMake tree (`sorx_core`, `sorx_runtime`,
`sorx_adapters`, and optional `sorx_quickfix`). `SorRuntime` is the embedding
interface exercised by the in-process acceptance suite, and `SorDaemon`
(`sorxd --config <path> [--ready-file <path>]`, `#17`) runs the unified router
as a standalone daemon with northbound TCP SOBP v1 client order ingress
separated from loopback-only `SRXM` v1 local management IPC. Live `sorxctl`
CLI inspection/administration subcommands (`#18`) and daemon/end-to-end
software latency benchmarking (`#19`) follow next in Milestone 4. Physical
power-loss durability and bare-metal latency SLAs require target hardware
qualification.

## Active target graph and three-plane boundaries

| Target (`sorx::*` export) | Cisco router plane / boundary | Active responsibility |
| --- | --- | --- |
| `sorx_core` (`sorx::core`) | Management, Control primitives, Forwarding | Self-contained, protocol-, socket-, thread-, and clock-free router core (`sorx_core_protocol_boundary`): `RouteRib` and `FibCompiler` (`CandidateTable`), `RouteKernel` and `EmbeddedForwarder`, integer `AdaptivePolicy`, pre-trade `RiskKernel`, `FixedL3Book`, two-phase A/B `FeedArbiter`, `CoreEventTranscriptCodec`, and `support/{endian_io,crc32c,sha256}`. |
| `sorx_runtime` (`sorx::runtime`) | Management loader, Control feed/telemetry, Forwarding coordinator | `SorRuntime` single-owner coordinator, strict `sorx_version: 1` YAML loader and canonical SHA-256 route-critical hash (`ConfigurationLoader`), cross-process `ExclusiveFileLock`, `Journal` / `TransitionJournal` / `IncrementalStateTracker` (`"SRD2"` `O(Δ)` deltas and lazy `"SBP2"` packed recovery bases), synchronous `ICommitLog` (`RingFramCommitLog`, `FileCommitLog`, `InMemoryCommitLog`), `DispatchPipeline`, `CancelPipeline`, `RecoveryLedger`, protocol-neutral `md::FeedEngine`, lock-free `telemetry::SnapshotPublisher`, and offline `sorxd` / `sorxctl` `--check-config` validation. |
| `sorx_adapters` (`sorx::adapters`) | Protocol, session & daemon adapters | Northbound fixed big-endian SOBP v1 (`sobp_v1`, `SessionAuthenticator`, pre-allocated `SobpIngressServer` implementing `IParentReportSink`, and `SobpClient`), loopback-only CRC32C-framed `SRXM` v1 management IPC (`ManagementServer`, `ManagementClient`), portable Linux CPU affinity / `SO_BUSY_POLL` tuning (`host_tuning`), live `SorDaemon` orchestrator (`daemon`), southbound `MockXFix44Profile` and `MockXFix44WireIdentityFactory`, and native MockX ITCH/MoldUDP64 + SoupBinTCP/GLIMPSE market-data adapter and session (`MockXMdAdapter`, `MockXMdSession`). |
| `sorx_quickfix` (`sorx::quickfix`) | Control & venue transport (`SORX_ENABLE_QUICKFIX=ON`) | `QuickFixSessionAdapter` (with persistent `FileStoreFactory` sequence/message recovery), concrete per-venue `MockXVenueRuntime`, and `make_quickfix_daemon_venue_factory()` for live `sorxd` FIX 4.4 order entry (plus `sorx_exchange_runner` and `sorx_exchange_daemon_client` when `BUILD_TESTING=ON`). |

## Implemented foundation

| Area | Implemented contract |
| --- | --- |
| Forwarding dataplane (`sorx_core`) | `RouteKernel` and `EmbeddedForwarder` own parent, child, risk, and execution-dedupe transitions. Configured capacities bound active parents, archived children, completed parents, and execution deduplication. Each instrument explicitly selects `price_priority` or `adaptive` ranking; an unassigned order receives `AlgorithmUnassigned` and creates zero children. Finite quote age evaluates strictly against monotonic `CoreEvent::observation_time_ns` stamped once at `SorRuntime` coordinator ingress (`#37`), keeping `sorx_core` free of host clock reads. |
| Execution deduplication (`sorx_core`) | Non-evicting `(venue, session_epoch, ExecID)` open-addressed table physically sized to `2 * capacities.executions` (`<= 0.50` load factor at `100%` logical occupancy, indexed by `execution_occupancy_bits`) with logical admission pinned to `capacities.executions` and quantity-based `venue_ordered + 2` per-child credit reservations (`#35`, `#36`). |
| Pre-trade risk (`sorx_core`) | Non-mutating, generation-pinned client/account plans (`RiskKernel`) with authenticated deltas; quantity/notional/collar/permission/restricted-symbol/open-order controls; bounded request dedupe; independent normal/cancel token buckets; `O(1)` reservation/fill/release counters; and bounded `"SXRK"` v2 recovery import/export. Partial IOC remainder release is projected into the durable record before mutation. |
| Adaptive policy (`sorx_core`) | Bounded integer evaluator (`AdaptivePolicy`) integrated with `RouteKernel` planning for instruments assigned `adaptive`. Eligibility uses pinned venue, market, and risk state; ranking uses supplied policy, fee, metric, and compliance generations. |
| Dispatch & TX boundary (`sorx_runtime`) | `DispatchPipeline` encodes frames into caller-owned buffers, preflights `VenueTxQueues` and synchronous `ICommitLog` capacity, commits compact v2 dispatch intents (`<= 128` bytes for one- and two-child dispatches and cancels, with optional `ICommitLog` TCA batch capture), and enqueues `AuthorizedFrame` values gated by `CommitGatedOrderEntrySession` (`#11`). `SorRuntime` commits `DispatchStarted` before releasing effects via `poll_egress_into`, and each venue retains reserved cancel capacity. |
| Cancel/replace (`sorx_core`, `sorx_runtime`) | Direct cancel (`RouteKernel`, `CancelPipeline`) uses the child's recorded venue, session epoch, and original wire ID, generating distinct retry cancel `ClOrdID` attempt ordinals after `CancelRejected` (`#35`). Replace (`RouteKernel`, `CancelThenReplaceGate`) rejects `CancelPending`, `Suspended`, and `Routing` states, waits for terminal ownership of old children, and carries racing fills into the quantity available to the new revision. Uncertain exposure remains reserved for reconciliation. |
| Market data (`sorx_core`, `sorx_runtime`, `sorx_adapters`) | Startup-sized intrusive L3 order/level storage, open-addressed order index, bounded transactional undo, changed-only book slices, registered-buffer canonical L3 decode (`FixedL3Book`), and two-phase A/B sequence/gap/heartbeat/age arbitration (`FeedArbiter`) live in `sorx_core`. Protocol-neutral snapshot/stitch/live continuity (`md::FeedEngine`) lives in `sorx_runtime`, fed by native MockX ITCH/MoldUDP64 and SoupBinTCP/GLIMPSE decoding (`MockXMdAdapter`, `MockXMdSession`) in `sorx_adapters`. `SorRuntime` journals normalized view publications and rolls back normal-lane-saturated control/view updates in `O(1)` with zero heap allocations (`#38`). The MockX exchange fixture verifies immediate withdrawal on a dropped MoldUDP64 sequence and eligibility restoration after a fresh GLIMPSE snapshot (`#34`). |
| Synchronous commit log & `O(Δ)` recovery (`sorx_runtime`) | `ICommitLog` (`RingFramCommitLog` 176-byte slots, `FileCommitLog`, `InMemoryCommitLog`) and `Journal` / `TransitionJournal` enforce distinct `Normal`, `Cancel`, and `Reconciliation` durability reserves. `IncrementalStateTracker` and `SegmentedRuntimeImage` decompose canonical `"SXRS"` v3 state (`"SFWDR3"` + `"SXRK"` v2) into six sections, emitting compact `"SRD2"` `O(Δ)` section deltas on steady-state batches and assembling `"SBP2"` packed recovery bases lazily on initial commit or bounded `RingFRAM` base rotation via `O(1)` pre-computed byte bounds (`#36`). An optional atomic `.checkpoint` file accelerates startup, and `RecoveryLedger` verifies commit receipts against v2 dispatch records and v2 checkpoints. |
| Client protocol (`sorx_adapters`) | Fixed big-endian SOBP v1 messages (`sobp_v1`), caller-owned encode buffers, strict decode/CRC32C/semantic checks, heartbeat state, idempotent request cache, and independent normal/cancel credits. `SessionAuthenticator` (`session_auth`) can be created only from a single-use verified-logon capability; its fixed envelope binds session, epoch, direction, key generation, and sequence, consuming sequence numbers consistently on credit exhaustion. Production `IAuthenticationKeyProvider` and `IMacProvider` backends remain external integration gates. |
| MockX FIX 4.4 & QuickFIX venue runtime (`sorx_adapters`, `sorx_quickfix`) | `MockXFix44Profile` and route-time `MockXFix44WireIdentityFactory` (`sorx_adapters`) build outbound FIX 4.4 `NewOrderSingle`/`OrderCancelRequest` messages and normalize inbound execution and cancel-reject reports (populating protocol-neutral `cancel_wire_order_id`). Optional `QuickFixSessionAdapter` (`FileStoreFactory` sequence/message persistence) and concrete per-venue `MockXVenueRuntime` (`sorx_quickfix`) publish immutable venue adjacency generations, bridge callbacks through bounded queues, and keep `SorRuntime` recovery-only until feed, session, and `Prepared`-only unsent child reconciliation agree. |
| Configuration, live `sorxd` daemon & CLI boundary (`sorx_runtime`, `sorx_adapters`, `sorx_quickfix`, `sorxd`, `sorxctl`) | `ConfigurationLoader` validates strict `sorx_version: 1` YAML (`#12`) and computes the canonical SHA-256 route-critical digest (keeping operational `daemon.*` and venue transport locators outside the route-critical hash). Both `sorxd` and `sorxctl` support `--help`, `--version`, and offline `--check-config`. `sorxd --config <path> [--ready-file <path>]` (`#17`) acquires exclusive cross-process state/journal/WAL locks, boots `SorRuntime` in `RecoveryOnly` mode, reconciles `Prepared` children as `DefinitelyUnsent` while keeping other nonterminal recovered children `Ambiguous` across reconnects until definitive venue execution reports arrive, runs native MockX ITCH/GLIMPSE + QuickFIX 4.4 venue sessions, serves northbound TCP SOBP v1 orders/cancels on `daemon.ingress_listen` separated from loopback-only `SRXM` v1 management IPC on `daemon.management_listen`, applies optional Linux `sched_setaffinity`/`SO_BUSY_POLL` tuning with non-fatal portable fallback, and performs cancel-draining checkpoint-flushing shutdown. Live `sorxctl` operator CLI subcommands are queued for `#18`. |
| Telemetry & packaging (`sorx_runtime`, CMake) | Lock-free-copy `telemetry::SnapshotPublisher` publishes queue watermarks, readiness, per-venue feed/TX/credit metrics, active parent/child/risk counters, Tier-0/Tier-1/PTP/NIC/thermal fields, and fixed stage latency histograms; `SorRuntime::trace()` and `inspect()` query the serialized coordinator deterministically. CMake installs and exports `sorx::core`, `sorx::runtime`, `sorx::adapters`, optional `sorx::quickfix`, `sorxd`, `sorxctl`, appliance YAML/deploy assets, and documentation (`sorx_install_consumer_smoke`). |

The embedded exchange uses the following order path.

```text
runtime.submit(parent)
    -> stamp monotonic CoreEvent::observation_time_ns at coordinator ingress
    -> pin configured FIB, assigned algorithm, live books, and venue/ExecID credits
    -> plan child quantities, risk reservations, ExecID credits, and wire identities
    -> commit the prepared transition ("SRD2" O(Δ) delta or lazy "SBP2" base) and queue effects
    -> commit DispatchStarted and return the effect to its venue adapter
    -> send on the recorded session and publish the local dispatch result
    -> apply venue reports to the child, parent, ExecID dedupe table, and outstanding risk
```

An identical parent retry returns its recorded identity. Each new order in
the bounded queue holds normal durability capacity for its dispatch. If the
send outcome is uncertain, recovery retains the reservation and requires
reconciliation on the recorded venue and session before releasing quantity.

## Execution deduplication and durable session replay watermarks

`RouteKernel` enforces idempotent execution accounting across duplicate,
reordered, and post-restart venue reports through a non-evicting
`(venue, venue_session_epoch, ExecID)` open-addressed table:

1. **Logical capacity over `2x` physical probe slack (`#36`)**:
   - Logical deduplication capacity (`execution_key_capacity` and
     `SorSnapshot::execution_dedup_capacity`) remains pinned to configured
     `capacities.executions` (for example `8,192` keys in
     `configs/appliance/sorx-verdin.yaml`).
   - The underlying open-addressing `executions` vector is physically sized to
     `2 * capacities.executions`, bounding probe load factor to `<= 0.50` even
     at `100%` logical occupancy and indexing occupied slots via
     `execution_occupancy_bits` (`O(occupied)` pending-report scans and `"SRD2"`
     / `"SBP2"` serialization with zero empty-slot scans).
2. **Quantity-based `venue_ordered + 2` logical credit reservation (`#35`)**:
   - Before admitting a route (`required_execution_keys_for_plan`), each
     planned child reserves `venue_ordered + 2` logical `ExecID` credits against
     `unreserved_execution_slots() = execution_key_capacity - min(execution_key_capacity, occupied_execution_keys + reserved_execution_keys)`:
     - `1` working-acknowledgement credit (`reserved_ack_credits = 1`),
     - `venue_ordered` trade-fill credits
       (`reserved_fill_credits = venue_quantity.units`, covering worst-case
       `1`-lot partial fills in exact venue quantity units), and
     - `1` terminal-status credit (`reserved_terminal_credits = 1`) for a
       distinct `Canceled`, `Rejected`, or non-trade `Filled` report.
   - If the sum across planned children exceeds `unreserved_execution_slots()`,
     planning fails closed with `IngressSaturated` (`CapacityExceeded`) before
     mutating parent, child, or risk state. Admitted open children therefore
     cannot be starved of fill or terminal deduplication slots by later traffic.
   - Trade reports consume `min(reserved_fill_credits, max(1, venue_last_units))`,
     terminal statuses consume `reserved_terminal_credits`, and working acks
     consume `reserved_ack_credits`. Non-essential status or `CancelRejected`
     reports consume unreserved slack when available and bypass table insertion
     when unreserved slack is zero, preserving reserved slots for open children.
   - When a child reaches a terminal state, any unused *reserved* credits return
     to `unreserved_execution_slots()`, while occupied `(venue, epoch, ExecID)`
     entries remain retained and persisted across `"SXRS"` v3 / `"SBP2"` /
     `"SRD2"` recovery.
3. **Why durable session replay watermarks are required before `ExecID` slot retirement**:
   - Child terminal completion alone does **not** prove transport sequence
     finality. On a sequence-numbered venue session such as FIX 4.4, a
     disconnect/reconnect `ResendRequest` (`35=2` / `PossDupFlag=Y`), a delayed
     adapter callback, or a crash restart across asynchronously flushed QuickFIX
     `FileStore` sequence counters (`SenderSeqNum` / `TargetSeqNum`) and
     `SorRuntime` journal commits can re-deliver an execution report for an
     already-archived child.
   - Evicting or recycling occupied `(venue, epoch, ExecID)` slots on child
     completion (or via blind FIFO/LRU eviction) before proving the transport
     will never replay that inbound sequence range could allow a replayed
     historical `ExecID` to miss the deduplication table.
   - Any future `ExecID` slot retirement or recycling mechanism must therefore
     be gated by a **durable, monotonically committed per-`(venue, session_epoch)`
     inbound session replay watermark** conservatively lower-bounding the
     transport session store's committed inbound `TargetSeqNum` high-water mark,
     retiring only `(venue, epoch, ExecID)` entries whose inbound session
     sequence is provably at or below that durable non-replay floor (while a
     session-epoch bump already isolates keys under a new `epoch`).

## Archived and superseded components

To keep the active build focused on the verified four-target router, experimental
and superseded modules were archived or retired prior to `#39`:

- **Archived on tag [`v0.2.0-experimental-archive`](https://github.com/lehajamb/sorx/tree/v0.2.0-experimental-archive) (`#7` / PR `#25`)**:
  - uncertified native venue order-entry codecs (Nasdaq OUCH 5.0/SoupBinTCP and
    Cboe EDGX BOE);
  - standalone market-data decoders (full Nasdaq ITCH 5.0 directory/locate/
    rollover decoder and Cboe EDGX PITCH decoder);
  - standalone fixed-buffer northbound FIX 4.4 (`D`/`F`/`G`/`q`) to SOBP
    translator;
  - segmented Tier-0/Tier-1 Audit reference collector, recorder-backed retention
    rebinding source, and audit transport protobuf definitions;
  - active/standby HA witness, lease, fencing, and replication gate;
  - `sorx::platform::evaluate_readiness` hardware/OS readiness evaluator
    (TPM/PCR, measured boot, PLP NVMe, hugepages/memlock, and governor/C-state
    checks).
- **Superseded in Milestone 2 (`#11` / PR `#30`, `#12` / PR `#31`)**:
  - the software `DurableEffectPermit` / FPGA per-effect token-permit ceremony
    was replaced by `< 100 µs` synchronous `ICommitLog` commit-before-TX
    (`CommitReceipt` and `CommitGatedOrderEntrySession`) targeting the Verdin
    SPI/FRAM + eMMC appliance profile (`#11`);
  - legacy INI configuration parsing and `DeviceConfigV2` protobuf schemas were
    replaced by strict `sorx_version: 1` YAML validation and canonical SHA-256
    route-critical hashing (`#12`).
- **Preserved cutover verification evidence (`#34` / `#35`)**:
  - tag [`mockx-verdin-cutover-evidence`](https://github.com/lehajamb/sorx/tree/mockx-verdin-cutover-evidence)
    preserves the pre- and post-cutover Dockerized MockX FIX logs, HTTP depth
    snapshots, `A-first` and `B-first` terminal-order reconciliations, and the
    exchange round-trip illustration outside the active source tree.

## Explicitly not implemented or qualified

The following work cannot be represented honestly by portable host memory or OS
filesystem backends and remains outside the active software tree or pending
target hardware qualification:

- live `sorxctl` CLI inspection/administration subcommands against `sorxd`'s
  loopback `SRXM` v1 management endpoint (`#18`) and reproducible end-to-end
  daemon latency benchmarking (`#19`);
- physical Verdin SPI/FRAM (or mirrored STT-MRAM/PCIe) persistence barriers,
  destructive cold power-loss testing, peer-to-peer or kernel-bypass NIC
  datapaths (`ef_vi`/TCPDirect/Onload, registered-buffer RX/TX, queue/core
  pinning, or hardware bitstreams), and external RX-to-TX hardware-timestamped
  sub-10-microsecond latency qualification (see
  [Hardware qualification](HARDWARE_QUALIFICATION.md));
- networked and exchange-certified production Nasdaq ITCH/MoldUDP64/GLIMPSE/OUCH
  and Cboe PITCH/Gap/Spin/BOE sessions, SIP/protected-quote ingestion, live
  order-status queries, drop-copy ingestion, and venue UAT/certification (active
  `main` implements MockX ITCH/GLIMPSE and MockX FIX 4.4 / QuickFIX; the
  experimental Nasdaq/Cboe codecs archived on `v0.2.0-experimental-archive`
  were uncertified foundations);
- durable per-`(venue, session_epoch)` inbound session replay watermarks for
  long-lived `ExecID` deduplication slot retirement/recycling, durable SOBP/FIX
  session-store provisioning, and automated drop-copy supervisors binding live
  transports to the recovery-only ledgers;
- production Tier-1 PLP-NVMe audit storage, signed segment roots, and an mTLS
  audit server (only optional `ICommitLog` TCA batch hooks and telemetry
  sequence counters exist in active `main`; the segmented reference collector
  was archived on `v0.2.0-experimental-archive`);
- networked FIX client gateways, authenticated management APIs, external AAA,
  production SOBP `IMacProvider` / `IAuthenticationKeyProvider` (TPM/PKCS#11/
  HSM) implementations, target-backed checkpoint signature verification,
  licensing, support bundles, and A/B image update/rollback agents;
- HA replication transports, witness services, venue-session fencing, and live
  takeover reconciliation;
- fixed Linux appliance image builds, factory provisioning, thermal/power/
  component-failure qualification, regulatory operating procedures, 72-hour
  full-load soak, and bare-metal SLA certification evidence. No hardware SLA is
  claimed from the portable tests.

The portable tests exercise committed bytes on local files and caller-backed
FRAM storage. Physical power interruption, persistence barriers, and wire
latency require measurements on the target hardware.

## Build and verification

From the repository root on Linux, build the default targets, run their tests,
and validate the example appliance configuration:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/sorxd --check-config configs/appliance/sorx-verdin.yaml
```

`sorxd` and `sorxctl` provide help, version reporting, and offline YAML
validation, and `sorxd --config <path> [--ready-file <path>]` launches the live
router daemon. For the Docker/QuickFIX embedded and live `sorxd` exchange
workflows, their reconciliation artifacts, and the
`mockx-verdin-cutover-evidence` archive links, see
[the exchange fixture](../tests/exchange_mockx/README.md).

[Hardware qualification](HARDWARE_QUALIFICATION.md) defines the bare-metal
measurement boundary and release criteria. For portable `/O2 /Ob2` software
persistence and retained-history scaling measurements across `RingFRAM` and
`FileJournal` (`#36`), see
[the Verdin software performance baseline](VERDIN_PERFORMANCE_BASELINE.md).
