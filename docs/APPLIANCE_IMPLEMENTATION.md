# SORX appliance implementation boundary

The embedded runtime and the native dispatch components use the same
startup-sized forwarding owner. `SorRuntime` is the embedding interface used
by the exchange fixture. The command-line daemon's live activation is tracked
in #17. Power-fail and hardware latency qualification require target hardware.

## Implemented foundation

| Area | Implemented contract |
| --- | --- |
| Dataplane | `RouteKernel` owns parent, child and risk transitions. Configured capacities bound active parents, retained terminal identities and execution deduplication. Each instrument explicitly selects price/priority or adaptive ranking. An unassigned order receives `AlgorithmUnassigned` and creates zero children. |
| Pre-trade risk | Non-mutating, generation-pinned client/account plans with authenticated deltas; quantity/notional/collar/permission/restricted-symbol/open-order controls; bounded dedupe; independent normal/cancel token buckets; O(1) reservation/fill/release counters; and bounded recovery import/export. Partial IOC remainder release is projected into the durable record before mutation. |
| Dispatch | The native dispatch pipeline encodes frames, preflights TX capacity and commits a v2 intent before enqueueing. Each child binds its recorded venue, session, quantity and wire identity. The optional audit batch records exact frames and pinned route inputs. |
| TX boundary | Native normal and cancel queues carry `AuthorizedFrame` values with the frame, commit sequence and lane. The embedded adapter consumes a committed dispatch attempt via `SorRuntime::poll_egress_into`. Each venue has reserved cancel capacity. |
| Cancel/replace | A direct cancel uses the child's recorded venue, session epoch and original wire ID. A replace waits for terminal ownership of the old children and carries racing fills into the quantity available to the new revision. Uncertain exposure remains reserved for reconciliation. |
| Market data | Startup-sized intrusive L3 order/level storage, open-addressed order index, bounded transactional undo, changed-only book slices, direct registered-buffer decode, and two-phase A/B sequence/gap/heartbeat/age arbitration. Native ITCH 5.0/MoldUDP64 and EDGX PITCH decoders emit one source-sequence-ordered action stream, use transactional directory/locate updates, normalize rollovers, and expose bounded recovery request/response seams. The embedded runtime journals normalized view publications. The MockX exchange fixture checks withdrawal on a sequence gap and eligibility after a fresh GLIMPSE snapshot. |
| Recorder model | The synchronous native recorder accepts compact commit intents. One- and two-child dispatches and cancels fit within 128 bytes. The transition journal can fragment an embedded transaction across bounded slots and seal it with a commit marker. Normal, cancel and reconciliation lanes have distinct capacity rules. |
| Fast recovery | The embedded runtime replays committed recovery bases and packed deltas in order. It retains the preceding base and its deltas until a replacement base commits. An optional file checkpoint accelerates startup. Native dispatch recovery verifies commit receipts against v2 dispatch records and restores route and risk state through the same forwarding owner. |
| Audit | The recorder-backed source verifies token/batch integrity. It defaults to unverified/zero retention; a nonzero value requires authenticated capacity/rate/generation evidence and is rebound to live recorder capacity using worst-case 4-KiB slot accounting. The segmented reference collector rejects skipped, out-of-order or hash-discontinuous records, resumes only from the sink's highest contiguous sequence/hash, and acknowledges only a committed contiguous range. Acknowledgement remains metadata and does not gate Tier-0 recycling in Tier-1-protected mode. The checked-in source exposes Tier-0 capacity only, and the protobuf defines transport messages, but a qualified Tier-1 source and mTLS server are absent. |
| Client protocol | Fixed big-endian SOBP v1 messages, caller-owned encode buffers, strict decode/CRC/semantic checks, heartbeat state, idempotent request cache, and independent normal/cancel credits. A `SessionAuthenticator` can be created only from a single-use verified-logon capability; its fixed envelope binds session, epoch, direction, key generation and sequence. Authenticated credit exhaustion consumes the sequence consistently. Production MAC/KDF/HSM providers remain an integration gate. |
| FIX compatibility | A separate, fixed-buffer FIX 4.4 translator accepts the bounded D/F/G/q subset, validates framing/checksums/identities, derives stable request/parent identities, emits the common SOBP descriptors and encodes bounded outbound acknowledgements/reports. Socket, logon, mTLS and certification services remain outside this library slice. |
| Venue protocols | Allocation-free Nasdaq OUCH 5.0/Soup and Cboe EDGX BOE codec foundations use caller-owned buffers, exact integer fields, registered route-time identity planners and native new/cancel encoders. An end-to-end test covers native dispatch, cancel, replay, checkpoint, restart and retry with unchanged original identity. The codecs remain explicitly uncertified; session networking, recovery/drop-copy and exchange UAT are release gates. |
| Adaptive policy | The bounded integer evaluator integrates with `RouteKernel` planning for instruments assigned `adaptive`. Eligibility uses the pinned venue, market and risk state. Ranking uses the supplied policy, fee, metric and compliance generations. |
| Configuration | `sorxd` and `sorxctl` validate strict SORX v1 YAML offline. Successful validation prints the account, instrument/venue/route counts, and canonical SHA-256 route-critical digest. |
| HA | The bounded gate enforces local- versus dual-durable authorization, monotonic leadership/witness tuples, lease expiry and fencing. Revocation clears authority but retains the authenticated anti-replay floor; takeover remains recovery-only until accounting and venue-session reconciliation complete. Witness/replication transports are absent. |
| Platform | Pure fail-closed readiness evaluation covers signed profile identity, CPU/NUMA/isolation, firmware, NIC queues/kernel bypass, PTP, hugepages/memlock, recorder qualification, PLP NVMe, secure/measured boot, TPM/PCR, governor and C-state facts. Production ignores certification relaxation masks and always requires hardware-persistent recorder facts plus cancel/reconciliation reserves. |
| Telemetry | Lock-free-copy snapshot publication for queue watermarks, feed state, risk use, recorder/NVMe lag, PTP, NIC drops, CPU/thermal state, and fixed latency histograms. The embedded `trace()` and `inspect()` methods query the serialized runtime. |
| Packaging | The default build produces `sorxd` and `sorxctl`. With testing and QuickFIX enabled, it also builds the embedded exchange runner. CMake installs the appliance executables alongside the libraries and appliance configuration example. |

The embedded exchange uses the following order path.

```text
runtime.submit(parent)
    -> pin configured FIB, assigned algorithm, live books and credits
    -> plan child quantities, risk reservations and wire identities
    -> commit the prepared transition and queue its venue effects
    -> commit DispatchStarted and return the effect to its venue adapter
    -> send on the recorded session and publish the local dispatch result
    -> apply venue reports to the child, parent and outstanding risk
```

An identical parent retry returns its recorded identity. Each new order in
the bounded queue holds normal durability capacity for its dispatch. If the
send outcome is uncertain, recovery retains the reservation and requires
reconciliation on the recorded venue and session before releasing quantity.

## Explicitly not implemented or qualified

The following work cannot be represented honestly by an in-memory Windows
test backend and still blocks a saleable production image:

- a qualified mirrored STT-MRAM PCIe board, real persistence barriers,
  hardware CRC/hash/token validation, and the FPGA “no TX without token”
  or matching per-effect permit assertion;
- ef_vi/TCPDirect/Onload or peer-to-peer DMA drivers, registered-buffer RX/TX,
  queue/core pinning, and a signed X3522 bitstream;
- complete networked and certified Nasdaq ITCH/MoldUDP64/GLIMPSE/OUCH and Cboe
  PITCH/Gap/Spin/BOE sessions, SIP/protected-quote ingestion, drop copy, and
  venue UAT/certification (the checked-in native codecs and recovery message
  seams are deliberately uncertified foundations);
- durable SOBP/FIX and venue session-store provisioning, live session recovery,
  drop-copy reconciliation, and the network supervisors which bind those
  services to the checked-in recovery-only ledgers;
- a mirrored direct-I/O PLP-NVMe segment backend, signed segment roots, and the
  mTLS audit network server (the checked-in Tier-1 sink and checkpoints are
  bounded in-memory/reference implementations; the Tier-0 audit adapter cannot
  advertise 900 seconds at the qualification rate, and no production Tier-1
  source supplies authenticated live capacity/rate evidence);
- the networked FIX gateway, authenticated management API, external AAA,
  production SOBP MAC/KDF and TPM/PKCS#11 secret/signature providers, durable
  configuration/audit database, licensing, support bundles, and the A/B
  update/rollback agent;
- target-backed signing and verification of production checkpoints;
- HA replication transport, witness service, venue-session fencing, and live
  takeover reconciliation;
- the fixed Linux installer/image build, factory provisioning, thermal/power/
  component-failure qualification, venue certification, and regulatory
  operating procedures;
- bare-metal hardware-timestamped latency, sustained/burst load, 72-hour soak,
  destructive power-loss, or exchange-certification evidence. No SLA is
  claimed from the portable tests.

The portable tests exercise committed bytes on local files and caller-backed
FRAM storage. Physical power interruption, persistence barriers and wire
latency require measurements on the target.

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
validation. For the Docker/QuickFIX exchange workflow and its reconciliation
artifacts, see [the exchange fixture](../tests/exchange_mockx/README.md).

[Hardware qualification](HARDWARE_QUALIFICATION.md) defines the bare-metal
measurement boundary and release criteria. For portable `/O2` software
persistence and retained-history scaling measurements across `RingFRAM` and
`FileJournal`, see [the Verdin software performance baseline](VERDIN_PERFORMANCE_BASELINE.md).
