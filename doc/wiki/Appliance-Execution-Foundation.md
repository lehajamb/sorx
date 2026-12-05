# Appliance execution foundation

Use this page when integrating or reviewing the bounded appliance libraries.
They implement routing, risk, dispatch and recovery contracts, but the shipped
process shells do not yet compose them into an operational appliance.

`SorRuntime` and the native dispatch components use the same startup-sized forwarding owner. A host selects the runtime interface, provides validated configuration and venue adapters, and opens the recovery gate after reconciliation. Live daemon activation is tracked in [#17](https://github.com/lehajamb/sorx/issues/17). [Embedded C++ API](https://github.com/lehajamb/sorx/wiki/Embedded-Cpp-API)

## Prepare dependencies before routing

The appliance path uses fixed capacities and a single coordinator owner.
Provision its state pools, book views, risk configuration, venue registry,
encoders, recorder and queues before admitting commands.

| Component | Integration contract |
| --- | --- |
| `dataplane::RouteKernel` | Owns parent, child and risk transitions against pinned books, credits and generations. |
| `risk::RiskKernel` | Provides bounded client/account limits, open-risk accounting and deduplication to the forwarding owner. |
| `fastpath::DispatchPipeline` | Plans and records the native dispatch, commits the risk and route updates, and queues encoded frames. |
| `fastpath::VenueTxQueues` | Carries frames and commit sequences in reserved normal and cancel rings. |

An instrument must have an explicit `price_priority` or `adaptive` assignment before it can create children. Each production venue registers a planner for its wire identities. Feed and order-entry readiness independently determine whether the venue is eligible.

Adaptive policy evaluates integer-valued, effective-dated evidence. Protected
quotes, permissions, health, capability, risk, throttles and credits constrain
eligibility before deterministic ranking. Decisions retain the policy, fee,
metric, weight and compliance generations used.

## Follow the dispatch order

```text
pin books, credits and generations
  -> plan risk and child ownership
  -> encode frames and preflight venue queue capacity
  -> commit the compact dispatch intent
  -> verify the commit receipt
  -> commit risk and route updates
  -> enqueue each native frame with its commit sequence
```

Each v2 native dispatch record identifies its child and venue. The optional audit batch carries pinned inputs, adaptive evidence and exact frames. A successful `DispatchPipelineResult` reports local queueing. Venue acknowledgements and fills arrive through the session adapter.

## Handle failures without losing ownership

A failed capacity check leaves the child available for a later authorized dispatch. In the embedded runtime an egress poll retains the head on journal backpressure, and a later poll can deliver a reserved cancel first.

A failure after durable authorization creates a recovery obligation. Replay restores the recorded venue, session epoch, wire ID and risk reservation. Reconcile uncertain quantity before routing can resume for it. Target power-cut tests establish physical persistence.

## Cancel, replace and recover

Cancels reuse the recorded venue, native session/wire identity and ownership
generation. They receive a new attempt ID and a cancel-lane durable batch
before transition and queueing. Normal-lane saturation must not consume the
separate cancel reservation. Duplicate cancels are idempotent; mass cancel is
cursor-bounded. Replacement waits for terminal or reconciled ownership.

Native recovery checkpoints use version 2 and preserve pending-cancel identity. The embedded runtime can also resume from a complete committed base and subsequent packed state deltas on its file journal or bounded recorder. Reconciliation resolves uncertain children using their recorded venue/session identity before their reserved quantity becomes available. [Persistence and recovery](https://github.com/lehajamb/sorx/wiki/Persistence-and-Recovery)

## Verify an integration

Use the dispatch, risk-dispatch, cancel, native-codec and recovery CTest
families described in [Testing and troubleshooting](https://github.com/lehajamb/sorx/wiki/Testing-and-Troubleshooting).
Exercise rejected generations, queue exhaustion, recorder failures,
post-durable failure, ambiguous ownership, restart and pending cancels.
Passing portable tests does not establish the hardware guarantees in
[Operations and qualification](https://github.com/lehajamb/sorx/wiki/Operations-and-Qualification).

## Source baseline

- [Implementation boundary and missing backends](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/docs/APPLIANCE_IMPLEMENTATION.md)
- [RouteKernel construction and planning contracts](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/include/sorx/dataplane/route_kernel.hpp)
- [Composite dispatch results and recovery requirements](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/include/sorx/fastpath/risk_dispatch_pipeline.hpp)
- [Exact-effect permits and recorder contracts](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/include/sorx/recorder/flight_recorder.hpp)
- [Composite recovery and checkpoint trust policy](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/include/sorx/recovery/risk_dispatch_recovery.hpp)
