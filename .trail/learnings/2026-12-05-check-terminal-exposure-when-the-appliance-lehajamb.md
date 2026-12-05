---
title: Check terminal exposure when the appliance journal reaches backpressure
author: Lehajamb
date: 2026-12-05
branch: codex/verdin-router
id: l-fb961c4b
scope: repo
status: active
src: agent
touches:
  - CMakeLists.txt
  - CMakePresets.json
  - README.md
  - cmake/SorxInstallConsumerTest.cmake
  - configs/appliance/sorx-verdin.yaml
  - configs/multi_mockx/sorx.yaml
  - doc/index.html
  - doc/wiki/Build-and-Installation.md
  - doc/wiki/Device-Configuration-and-CLI.md
  - doc/wiki/Embedded-Cpp-API.md
---

## Decided
Drive the configured Verdin ring to the first refused new order with a passive child already working. Verify that every earlier admitted order reaches its proper outcome and that the resting child can commit its cancel, dispatch it and account for the terminal venue report. Inspect the remaining open exposure after that report.

## Tried and ruled out
A fixed 220-order test passed after the first queue fix. Continuing the same workload exposed a refused terminal fill at 248 completions. A second workload interleaving an extra normal event happened to pass at a nearby boundary. A cancel-only check would have missed the five lots that remained reserved.

## Watch out
A normal child creates future demand for dispatch and execution records. Reserve enough durable space for those transitions while admitting new orders. Measure both orderings at actual backpressure, keeping the production reserve values intact. The number of completed orders varies with transition sizes.

In the code: configs/appliance/sorx-verdin.yaml sets 2048 slots with 128 for cancel and 64 for reconciliation. The sorx_fram_cancel_pressure target exercises the public runtime through tests/crash_matrix_tests.cpp.
