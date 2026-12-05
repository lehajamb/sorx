# SORX Wiki

The embedded C++20 smart-order router and native appliance libraries share a bounded forwarding owner. This wiki covers the embedding interface, exchange integration, durability and target-hardware qualification.

Current instructions describe this checkout. The November 2026 source and CI evidence document an earlier revision. [Historical source](https://github.com/lehajamb/sorx/tree/3234de923d6497b9a119c80485a717ac24d4e6fe)

## Choose a starting point

| Goal | Read next |
|---|---|
| Build SORX and see a deterministic two-venue order | [Getting Started](https://github.com/lehajamb/sorx/wiki/Getting-Started) |
| Install libraries or enable optional adapters | [Build and Installation](https://github.com/lehajamb/sorx/wiki/Build-and-Installation) |
| Embed routing in a C++ application | [Embedded Cpp API](https://github.com/lehajamb/sorx/wiki/Embedded-Cpp-API) and [Embedded Configuration](https://github.com/lehajamb/sorx/wiki/Embedded-Configuration) |
| Understand allocations and order ownership | [Routing and Risk](https://github.com/lehajamb/sorx/wiki/Routing-and-Risk) and [Order Lifecycle](https://github.com/lehajamb/sorx/wiki/Order-Lifecycle) |
| Connect market data and order entry | [Market Data](https://github.com/lehajamb/sorx/wiki/Market-Data) and [MockX and QuickFIX Integration](https://github.com/lehajamb/sorx/wiki/MockX-and-QuickFIX-Integration) |
| Recover after a process or session failure | [Persistence and Recovery](https://github.com/lehajamb/sorx/wiki/Persistence-and-Recovery) |
| Work on the appliance foundation | [Appliance Execution Foundation](https://github.com/lehajamb/sorx/wiki/Appliance-Execution-Foundation), [Device Configuration and CLI](https://github.com/lehajamb/sorx/wiki/Device-Configuration-and-CLI), and [Protocol and Connector Foundations](https://github.com/lehajamb/sorx/wiki/Protocol-and-Connector-Foundations) |
| Assess operational readiness | [Operations and Qualification](https://github.com/lehajamb/sorx/wiki/Operations-and-Qualification) |
| Test, troubleshoot, or contribute | [Testing and Troubleshooting](https://github.com/lehajamb/sorx/wiki/Testing-and-Troubleshooting) and [Contributing and Wiki Maintenance](https://github.com/lehajamb/sorx/wiki/Contributing-and-Wiki-Maintenance) |

## Two execution tiers at the pinned revision

| Tier | What exists | Integration boundary |
|---|---|---|
| Embedded runtime | `SorRuntime`, strict YAML configuration, per-instrument algorithm assignment, journal, feed and venue adapters | A hosting process supplies validated configuration, profile identities, venue events and reconciliation. The exchange fixture starts one or two MockX venues in Docker. |
| Appliance foundation | Bounded forwarding, risk, recorder, recovery and venue-protocol components | `sorxd` and `sorxctl` provide offline configuration validation. Live daemon activation follows in [#17](https://github.com/lehajamb/sorx/issues/17). |

Local exchange runs verify application behavior. Power-interruption tests and latency measurements require the target hardware.

```mermaid
flowchart TB
    Strategy["Hosting strategy"] --> API["Typed C++ API"]
    Config["Validated YAML / RouteRib"] --> Views["Configured candidates and assigned algorithms"]
    Feed["Feed and session owners"] --> Views
    API --> Runtime["SorRuntime / RouteKernel"]
    Views --> Runtime
    Runtime <--> Journal["Durable embedded journal"]
    Runtime --> Effects["Protocol-neutral effects"]
    Effects --> Adapters["Per-venue adapters"]
    Adapters --> Reports["Normalized reports"]
    Reports --> Runtime
```

The management plane compiles desired configuration, the control plane publishes readiness, and the forwarding plane owns each order transition. Per-venue views are versioned; they do not claim an atomic market snapshot across all venues.

## Contracts to retain

- Prices and quantities use exact integer units. Inexact configured conversions are rejected.
- Aggressive orders are protected IOC; passive orders are non-marketable GTC. Replacement cancels, accounts for terminal ownership, then routes a new revision.
- A successful receipt means validation, ingress sequencing and durable journal acceptance. Venue outcomes arrive asynchronously.
- An ambiguous child retains ownership and risk. Uncertain dispatch is never permission to route the same quantity elsewhere.
- Cancel traffic uses the recorded child mapping and reserved capacity, independent of fresh route selection.
- The appliance production gate rejects volatile reference durability. Its safe shells deliberately refuse runtime activation.

## Documentation and evidence

The [interactive visual guide](https://lehajamb.github.io/sorx/) illustrates the embedded routing, ownership and recovery contracts. It follows its own Pages deployment and can advance beyond this wiki's pinned revision.

The baseline [CI run](https://github.com/lehajamb/sorx/actions/runs/41337726992) passed Windows dependency-free and integration suites (46 and 47 tests). All three Linux builds failed on `AuthVerifyResult` aggregate-initialization warnings treated as errors. See [Testing and Troubleshooting](https://github.com/lehajamb/sorx/wiki/Testing-and-Troubleshooting) before selecting a platform.

Authoritative entry points: [README](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/README.md), [embedded architecture](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/docs/SORX_TARGET_ARCHITECTURE.md), [appliance implementation boundary](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/docs/APPLIANCE_IMPLEMENTATION.md), and [hardware qualification gates](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/docs/HARDWARE_QUALIFICATION.md).
