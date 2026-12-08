# Verdin software performance baseline

This document records repeatable software persistence and retained-history
scaling measurements for the embedded `SorRuntime` coordinator across
`RingFRAM` (`RingFramCommitLog`) and `FileJournal` (`Journal`).

## Scope boundary vs. hardware qualification

These measurements evaluate the portable C++20 software implementation running
on standard host memory (`RingFramCommitLog`) and OS filesystems
(`FileJournal`). They verify algorithmic complexity (`O(Δ)` incremental commit
and rollback latency independent of retained completed-order history), cache
footprint, and steady-state allocation invariance.

They do **not** replace or claim compliance with the bare-metal sub-10-µs
hardware-timestamped RX-to-TX qualification gate defined in
[Hardware qualification](HARDWARE_QUALIFICATION.md). Production SLA
certification requires physical peer-to-peer STT-MRAM/FRAM MMIO barriers,
destructive power-loss testing, and hardware packet timestamps on the target
Verdin appliance revision.

## Build-flag verification guardrail (`/O2 /Ob2` vs. `/Od /Ob0`)

Before running software latency benchmarks, verify that the CMake cache enables
full Release optimizations and inlining:

- **MSVC (`Visual Studio` / `Ninja`)**: `CMAKE_CXX_FLAGS_RELEASE` must contain
  `/O2 /Ob2 /DNDEBUG` (never a stale `/Od /Ob0` cache, which disables
  optimization/inlining and inflates CPU-bound serialization by ~3.1x).
- **GCC / Clang**: `CMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG`).

On Windows PowerShell, inspect the active build directory before benchmarking:

```powershell
Select-String -Path build/full-acceptance-msvc/CMakeCache.txt -Pattern "^CMAKE_CXX_FLAGS_RELEASE:"
# Expected: CMAKE_CXX_FLAGS_RELEASE:STRING=/O2 /Ob2 /DNDEBUG
```

## Pre-#36 `/O2 /Ob2` root-cause baseline (`O(history)` persistence)

Prior to #36, every accepted coordinator batch serialized the complete
`EmbeddedForwarder` + `RouteKernel` archive (`save_state_into`), unconditionally
compressed a full `RingFRAM` recovery base candidate (`encode_base`) even when
no base refresh was needed, and ran byte-oriented anchor/neighborhood delta
scans (`StateDeltaEncoder::encode`) across the shifted `archived`, `completed`,
and `executions` tables.

### Pre-#36 coordinator fill-commit 5-sub-stage breakdown (`/O2 /Ob2`)

| Retained Orders | State Image (KB) | 1. `RouteKernel::apply_borrowed` (us) | 2. `save_state_into` (us) | 3. `encode_base` [FRAM] (us) | 4. `StateDelta::encode` (us) | 5a. FRAM `append_batch` (us) | 5b. File `_commit` (us) | Total Pre-#36 FRAM Commit (us) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 6.0 | 11.85 | 748.3 | 160.5 | 383.9 | 90.7 | 2,522.5 | 1,395.3 |
| 1,000 | 502.8 | 4.03 | 1,172.9 | 9,072.4 | 21,190.6 | 468.8 | 2,233.7 | 31,908.7 |
| 4,000 | 1,934.5 | 8.10 | 5,481.1 | 45,833.4 | 120,221.2 | 4,813.9 | 12,839.9 | 176,357.7 |

### Pre-#36 fresh router wire-to-wire baseline (`N = 0..12`, Verdin `2,048`-slot FRAM / `8,192` executions)

| Medium | SOBP v1 Decode (us) | `submit()` (us) | `poll_egress()` (us) | FIX 4.4 Encode (us) | Outbound Wire-to-Wire (us) | `LocalDispatch` (us) | Fill Commit (us) | Full 4-Commit Lifecycle (us) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `RingFRAM` (2K Verdin) | 5.33 | 921.5 | 656.6 | 7.20 | 1,590.6 (p50 1,579.1) | 734.8 | 761.6 | 3,087.1 |
| `FileJournal` (NTFS) | 7.10 | 3,155.7 | 2,920.1 | 14.94 | 6,097.8 (p50 5,991.2) | 3,096.9 | 3,109.7 | 12,304.5 |

## Post-#36 incremental `O(Δ)` architecture

Issue #36 decouples steady-state commit and forwarding rollback work from
retained completed-order history while preserving the three-plane Cisco router
boundaries (`sorx_core_protocol_boundary`), priority `Cancel`/`Reconciliation`
lane reservations (`sorx_fram_cancel_pressure`), zero steady-state heap
allocations (`sorx_runtime_allocation_tests`), and canonical `"SXRS"` v3
(`"SFWDR3"` + `"SXRK"` v2) crash recovery:

1. **6-section canonical `"SXRS"` v3 decomposition (`IncrementalStateTracker` & `SegmentedRuntimeImage`)**:
   - Section 1 (`head`): runtime RIB/FIB prefix + `"SFWDR3"` forwarder head + `"SXRK"` v2 scalars/venues (`SWP1` word-patched when fixed-length).
   - Section 2 (`parents`): sparse parent reservation slots tracked per dirty slot (`0..1` slot on steady-state transitions) with `O(1)` `parent_index` + L1-resident `parent_slot_states`.
   - Section 3 (`archived`): append-only archived child stream (only newly archived tail items serialized).
   - Section 4 (`completed`): append-only completed parent stream (only newly completed tail items serialized).
   - Section 5 (`executions`): sparse execution-dedupe slots tracked via `execution_occupancy_bits` (`std::countr_zero`, `0` empty-slot scans).
   - Section 6 (`account_risk`): optional pre-trade risk recovery tail.
2. **Structured section delta (`"SRD2"`, record type `2001`, version `3`) & lazy segmented packed base (`"SBP2"`, record type `2002`, version `3`)**:
   - Steady-state batches emit compact `"SRD2"` payloads (`~150–480` bytes) with per-section continuity and CRC32C verification.
   - Bounded `RingFRAM` preflight (`can_admit_new_with_base_bytes`, `should_refresh_base_with_base_bytes`) uses exact `O(1)` pre-computed `"SBP2"` byte sizes; `"SBP2"` base assembly runs only on batch #1 or when the circular FRAM ring rotates its sealed recovery base.
3. **`2x` open-addressing execution-dedupe probe slack**:
   - `RouteKernel` sizes its physical `executions` probe table to `2 * capacities.executions` (`<= 0.50` load factor at `100%` logical occupancy) while keeping logical credit reservation and `SorSnapshot::execution_dedup_capacity` pinned to `capacities.executions`.
4. **`O(Δ)` forwarding transition rollback**:
   - Forwarding-plane admission rollbacks revert only touched parent/execution slots, inserted wire identities, and tail counters in place with zero heap allocations.

## Post-#36 measured `/O2 /Ob2` retained-history benchmark (`sorx_retained_history_benchmark`)

Measured with `build/full-acceptance-msvc/Release/sorx_retained_history_benchmark.exe --enforce-targets`
(`CMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG`, fixed active set of `8` working
`PassiveGTC` orders, `65,536`-slot `RingFRAM` and Windows NTFS `FileJournal`,
`32` sampled `submit`s and `16` sampled `fill`s / `cancel`s per retention stage,
including synchronous caller-to-coordinator thread handoff):

| Medium | Active Set | Retained Orders | Submit p50 / p95 / mean (us) | Fill p50 / p95 / mean (us) | Cancel p50 / p95 / mean (us) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `RingFRAM` | 8 | 1,000 | 50.5 / 81.5 / 55.8 | 24.9 / 43.6 / 32.3 | 21.2 / 44.2 / 25.0 |
| `RingFRAM` | 8 | 4,000 | 54.1 / 80.7 / 62.4 | 25.1 / 48.3 / 29.6 | 21.2 / 29.5 / 24.4 |
| `FileJournal` | 8 | 1,000 | 3,658.9 / 4,145.7 / 3,713.5 | 3,394.9 / 3,985.1 / 3,478.1 | 3,395.2 / 3,758.7 / 3,417.5 |
| `FileJournal` | 8 | 4,000 | 1,997.0 / 2,378.6 / 2,004.8 | 1,887.6 / 2,473.3 / 1,964.8 | 1,860.2 / 2,165.3 / 1,875.3 |

### Baseline provenance & normalized `/O2 /Ob2` vs. Issue #36 benchmark speedup

Two pre-#36 baselines exist in the repository history and must be distinguished
explicitly:

1. **Original Issue #36 `sorx_retained_history_benchmark` table (`3608d2d`, `/Od /Ob0 /DNDEBUG` Ninja cache)**:
   - Captured across all 36 `Submit` / `Fill` / `Cancel` (`p50 / p95 / mean`) cells before discovering that the local Ninja `build/CMakeCache.txt` had `CMAKE_CXX_FLAGS_RELEASE=/Od /Ob0 /DNDEBUG` (`~3.1x` CPU-bound penalty at `4,000` orders, `~4.1x` at `1,000` orders).
   - End-to-end speedup vs. that table (`time_*.png`, `speedup_*.png`): **`2,527x – 5,815x`** (`1,000` orders) and **`10,501x – 24,604x`** (`4,000` orders) on `RingFRAM` (`p50`); **`8.6x – 9.6x`** (`1,000` orders) and **`50.5x – 53.6x`** (`4,000` orders) on `FileJournal` (`p50`).
   - Its within-run **`4k ÷ 1k` scaling ratios (`scaling_*.png`) are build-flag invariant** (`4.03x – 4.45x` linear scaling pre-#36 vs. `0.67x – 1.12x` flat `O(1)` post-#36 on `RingFRAM`).
2. **True `/O2 /Ob2` pre-#36 coordinator fill-commit baseline (`31,908.7 us` at `1,000` and `176,357.7 us` at `4,000` on `RingFRAM`; `24,601.2 us` at `1,000` and `138,550.3 us` at `4,000` on `FileJournal`)**:
   - Strict apples-to-apples `/O2 /Ob2` speedup at `1,000` retained orders:
     - `RingFRAM`: **`632x – 1,505x` (`p50`)** (`572x – 1,276x` `mean`; **`988x`** mean fill-to-fill).
     - `FileJournal`: **`6.7x – 7.2x` (`p50`)** (`6.6x – 7.2x` `mean`).
   - Strict apples-to-apples `/O2 /Ob2` speedup at `4,000` retained orders:
     - `RingFRAM` (`< 100 us` target met across `p50`, `p95`, and `mean`):
       - `Submit`: **`54.1 us` p50 (`50.5 us` at `1,000`)** — **`~3,260x` faster** than pre-#36 `/O2` (`176.36 ms`).
       - `Fill`: **`25.1 us` p50 (`24.9 us` at `1,000`)** — **`~7,026x` faster** than pre-#36 `/O2` (`176.36 ms`; **`~5,958x`** mean-to-mean).
       - `Cancel`: **`21.2 us` p50 (`21.2 us` at `1,000`)** — **`~8,319x` faster** than pre-#36 `/O2` (`176.36 ms`).
     - `FileJournal` (bounded by OS `FlushFileBuffers` / `fsync` physical storage floor):
       - Flat **`~1.86–3.66 ms` p50 (`2.00 / 1.89 / 1.86 ms` at `4,000` orders)** — **`~69.4x – 74.5x` faster** than pre-#36 `/O2` (`138.55 ms`). (`FileJournal` settles from `~3.4–3.7 ms` at `1,000` orders to `~1.9–2.0 ms` at `4,000` orders because both stages run sequentially on the same open journal handle after disk-cache and extent warm-up.)

### End-to-end visual comparison against Issue #36 benchmark baseline

| Medium | Retained Orders | Speedup Range (`p50`, Issue #36 baseline -> #36) | Speedup Range (`p95`) | Speedup Range (`mean`) | Apples-to-Apples `/O2 /Ob2` Speedup (`p50`) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `RingFRAM` | 1,000 | **2,527x – 5,815x** | **2,072x – 3,729x** | **2,381x – 5,072x** | **632x – 1,505x** |
| `RingFRAM` | 4,000 | **10,501x – 24,604x** | **8,762x – 21,505x** | **9,297x – 21,786x** | **3,260x – 8,319x** |
| `FileJournal` | 1,000 | **8.6x – 9.6x** | **11.5x – 11.9x** | **9.2x – 10.0x** | **6.7x – 7.2x** |
| `FileJournal` | 4,000 | **50.5x – 53.6x** | **44.5x – 51.4x** | **45.6x – 49.8x** | **69.4x – 74.5x** |

#### 1. Latency before vs. now (log time axis)

**p50**

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/time_p50_dark.png">
  <img src="img/issue-36/time_p50_light.png" width="680" alt="Dumbbell chart of p50 latency before vs now on a log time axis">
</picture>

<details>
<summary><b>p95</b></summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/time_p95_dark.png">
  <img src="img/issue-36/time_p95_light.png" width="680" alt="p95 latency before vs now">
</picture>

</details>

<details>
<summary><b>mean</b></summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/time_mean_dark.png">
  <img src="img/issue-36/time_mean_light.png" width="680" alt="mean latency before vs now">
</picture>

</details>

#### 2. Speedup factor (log scale, vs. Issue #36 benchmark table)

**p50**

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/speedup_p50_dark.png">
  <img src="img/issue-36/speedup_p50_light.png" width="680" alt="Bar chart of p50 speedup factors on a log scale">
</picture>

<details>
<summary><b>p95</b></summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/speedup_p95_dark.png">
  <img src="img/issue-36/speedup_p95_light.png" width="680" alt="p95 speedup factors">
</picture>

</details>

<details>
<summary><b>mean</b></summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/speedup_mean_dark.png">
  <img src="img/issue-36/speedup_mean_light.png" width="680" alt="mean speedup factors">
</picture>

</details>

#### 3. Scaling with retained history (`4,000 ÷ 1,000` `O(Δ)` check, build-flag invariant)

`1.0x` = flat (independent of retained completed-order history); `4.0x` = linear in retained history.

**p50**

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/scaling_p50_dark.png">
  <img src="img/issue-36/scaling_p50_light.png" width="680" alt="Grouped bar chart of 4k over 1k latency ratios, baseline vs issue 36">
</picture>

<details>
<summary><b>p95</b></summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/scaling_p95_dark.png">
  <img src="img/issue-36/scaling_p95_light.png" width="680" alt="p95 4k over 1k latency ratios">
</picture>

</details>

<details>
<summary><b>mean</b></summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="img/issue-36/scaling_mean_dark.png">
  <img src="img/issue-36/scaling_mean_light.png" width="680" alt="mean 4k over 1k latency ratios">
</picture>

</details>

<details>
<summary><b>Raw Issue #36 benchmark baseline, per-cell speedups &amp; 4k ÷ 1k ratios</b></summary>

**Original Issue #36 `sorx_retained_history_benchmark` table (`3608d2d`, `/Od /Ob0` cache)**

| Medium | Active Set | Retained Orders | Submit p50 / p95 / mean (us) | Fill p50 / p95 / mean (us) | Cancel p50 / p95 / mean (us) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `RingFRAM` (64K slots) | 8 | 1,000 | `127610.7 / 168865.6 / 132868.4` | `132500.7 / 162309.8 / 130945.5` | `123277.6 / 164821.1 / 126792.9` |
| `RingFRAM` (64K slots) | 8 | 4,000 | `568113.7 / 707090.9 / 580158.0` | `534301.7 / 594454.5 / 532207.8` | `521606.1 / 634389.9 / 531566.5` |
| `FileJournal` | 8 | 1,000 | `31300.3 / 47897.8 / 33985.8` | `32536.5 / 45749.0 / 34393.4` | `32299.0 / 44555.5 / 34212.4` |
| `FileJournal` | 8 | 4,000 | `100893.2 / 111676.9 / 91683.4` | `98046.4 / 110090.2 / 89515.1` | `99722.3 / 111327.1 / 93314.3` |

**Speedup per cell (`Issue #36 table ÷ post-#36 /O2 /Ob2`)**

| Medium | Retained Orders | Submit p50 / p95 / mean | Fill p50 / p95 / mean | Cancel p50 / p95 / mean |
| --- | ---: | ---: | ---: | ---: |
| `RingFRAM` | 1,000 | `2,527x / 2,072x / 2,381x` | `5,321x / 3,723x / 4,054x` | `5,815x / 3,729x / 5,072x` |
| `RingFRAM` | 4,000 | `10,501x / 8,762x / 9,297x` | `21,287x / 12,308x / 17,980x` | `24,604x / 21,505x / 21,786x` |
| `FileJournal` | 1,000 | `8.6x / 11.6x / 9.2x` | `9.6x / 11.5x / 9.9x` | `9.5x / 11.9x / 10.0x` |
| `FileJournal` | 4,000 | `50.5x / 47.0x / 45.7x` | `51.9x / 44.5x / 45.6x` | `53.6x / 51.4x / 49.8x` |

**`4,000 ÷ 1,000` retained-history scaling ratios**

| Medium | Run | Submit p50 / p95 / mean | Fill p50 / p95 / mean | Cancel p50 / p95 / mean |
| --- | --- | ---: | ---: | ---: |
| `RingFRAM` | Pre-#36 | `4.45 / 4.19 / 4.37` | `4.03 / 3.66 / 4.06` | `4.23 / 3.85 / 4.19` |
| `RingFRAM` | #36 | `1.07 / 0.99 / 1.12` | `1.01 / 1.11 / 0.92` | `1.00 / 0.67 / 0.98` |
| `FileJournal` | Pre-#36 | `3.22 / 2.33 / 2.70` | `3.01 / 2.41 / 2.60` | `3.09 / 2.50 / 2.73` |
| `FileJournal` | #36 | `0.55 / 0.57 / 0.54` | `0.56 / 0.62 / 0.56` | `0.55 / 0.58 / 0.55` |

</details>

## Reproduction commands

### Windows (MSVC `/O2 /Ob2`, PowerShell)

```powershell
cmake --build build/full-acceptance-msvc --config Release --target sorx_retained_history_benchmark --parallel 4 -- /nodeReuse:false
.\build\full-acceptance-msvc\Release\sorx_retained_history_benchmark.exe --enforce-targets
```

### Linux (GCC / Clang `Release`)

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target sorx_retained_history_benchmark --parallel
./build-release/sorx_retained_history_benchmark --enforce-targets
```
