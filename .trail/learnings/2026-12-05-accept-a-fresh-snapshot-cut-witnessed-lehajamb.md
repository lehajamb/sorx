---
title: Accept a fresh snapshot cut witnessed during recovery
author: Lehajamb
date: 2026-12-05
branch: codex/verdin-router
id: l-26b33c09
scope: repo
status: active
src: agent
touches:
  - CMakeLists.txt
  - CMakePresets.json
  - README.md
  - configs/appliance/sorx-verdin.yaml
  - configs/multi_mockx/sorx.yaml
  - doc/index.html
  - doc/wiki/Build-and-Installation.md
  - doc/wiki/Device-Configuration-and-CLI.md
  - doc/wiki/Getting-Started.md
  - doc/wiki/MockX-and-QuickFIX-Integration.md
---

## Decided
Allow the fresh GLIMPSE cut to include live sequence numbers received while the recovery request is in flight. Still require the buffered stream to stitch contiguously at that cut before publishing a healthy book.

## Tried and ruled out
Using the high-water mark from the instant of the request rejected a valid fresh snapshot when the real exchange had already processed the next passive seed. With the second GLIMPSE login held, forwarding sequence 9 after dropping sequence 8 proved that the recovering client had witnessed the newer cut.

## Watch out
A successful logon is insufficient evidence of recovery. Confirm A withdraws while B remains eligible, release the fresh login, then prove A can trade from the reconstructed book.

In the code: src/adapters/mockx_md.cpp, tests/mockx_md_tests.cpp, and tests/exchange_mockx/gap_relay.py. The Docker case drops sequence 8 and returns to a verified contiguous book at 10.
