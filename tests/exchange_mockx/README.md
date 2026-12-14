# Embedded SORX exchange tests

These cases connect the host's QuickFIX-enabled embedded SORX runtime to independent Dockerized MockX exchanges. The fixture uses MockX revision `50436ddb2bbe1c7de187dc88f6431ce463158d53` and the Compose services, FIX initiator and acceptor settings, liquidity, readiness checks, and native MoldUDP64 relays from `examples/cpp_sor`. The two-venue case is the default.

## Build on Windows with Docker Desktop

Run from the SORX root in PowerShell with Python 3.11+, CMake, Visual Studio's x64 C++ build tools, and the specified MockX checkout at `../mockx`. The sample prefix below is the installed QuickFIX dependency in the adjacent checkout. An equivalent CMake installation prefix works too.

```powershell
$prefix = (Resolve-Path ../mockx/examples/cpp_sor/vcpkg_installed/x64-windows).Path
$env:PATH = "$prefix/bin;$env:PATH"
cmake -S . -B build-exchange -G "Visual Studio 18 2026" -DSORX_ENABLE_QUICKFIX=ON "-DCMAKE_PREFIX_PATH=$prefix"
cmake --build build-exchange --config Release --target sorx_exchange_runner sorxd sorx_exchange_daemon_client --parallel 2 -- /nodeReuse:false
python tests/exchange_mockx/build_image.py ../mockx
```

The host build links the release QuickFIX libraries. An existing up-to-date MSVC build tree can be used in place of `build-exchange` to reuse compiled core objects. The image build streams a Git archive at the pinned revision into Docker and tags the result with that revision. The host runner uses each venue's published FIX, GLIMPSE, and relayed UDP port. The gap case also uses TCP port 18102.

## Run and inspect (embedded runner and live `sorxd` daemon)

```powershell
$runner = "build-exchange/Release/sorx_exchange_runner.exe"
python tests/exchange_mockx/run.py --runner $runner --case a --output build-exchange/evidence/a
python tests/exchange_mockx/run.py --runner $runner --case split --output build-exchange/evidence/split
python tests/exchange_mockx/run.py --runner $runner --case gap --output build-exchange/evidence/gap
python tests/exchange_mockx/report_order.py --runner $runner --output build-exchange/evidence/orders

$sorxd = "build-exchange/Release/sorxd.exe"
$client = "build-exchange/Release/sorx_exchange_daemon_client.exe"
python tests/exchange_mockx/run_daemon.py --sorxd $sorxd --client $client --case a --output build-exchange/daemon-evidence/a
python tests/exchange_mockx/run_daemon.py --sorxd $sorxd --client $client --case split --output build-exchange/daemon-evidence/split
python tests/exchange_mockx/run_daemon.py --sorxd $sorxd --client $client --case gap --output build-exchange/daemon-evidence/gap
python tests/exchange_mockx/run_daemon.py --sorxd $sorxd --client $client --case lifecycle --output build-exchange/daemon-evidence/lifecycle
```

`run_daemon.py` validates a strict `sorx_version: 1` YAML file offline via `sorxd --check-config`, starts `sorxd --config ... --ready-file ...` as a standalone daemon process, drives northbound client orders/cancels over TCP **SOBP v1** (`daemon.ingress_listen`) while inspecting readiness, books, and durable state over loopback **SRXM v1** management IPC (`daemon.management_listen`), reconciles `a`/`split`/`gap` with `reconcile.py`, and in `lifecycle` exercises passive GTC cancel, journaled venue withdrawal, orderly shutdown, and process restart reattaching to the durable journal, checkpoint, and QuickFIX `FileStore`.

Run one case at a time because they share published ports. Use a fresh output directory for each run. Each invocation generates its own Compose project, starts only the selected exchange(s), waits for readiness, resets and seeds the books over dedicated FIX sessions, and starts the SORX runner. A-only selects both the A seed session and A liquidity from the pinned seeder. The gap relay drops an observed A data packet after the initial LIVE snapshot, forwards later packets, and holds the next upstream GLIMPSE connection while B executes the protected order.

The case directory contains the exact Compose, seed, runner and teardown commands in `commands.log`, the Docker image ID, both source revisions, the runner executable hash, before/after HTTP books, the runner's parent, child and risk state, and both sides of each execution flow from the venues' QuickFIX logs. `reconciliation.log` records the independent calculation. The gap case also writes the dropped and forwarded sequences and the two snapshot cuts in `gap-control/gap-evidence.json`. The harness tears down its Compose project in a `finally` block.

The report-order case runs the split twice. Its host FIX relay holds one venue's terminal report until the other venue's terminal report appears in the committed journal. `A-first/terminal-order.json` and `B-first/terminal-order.json` preserve the observed ingress sequence, order ID and execution ID. `comparison.json` records the identical final state and economics.

The `mockx-verdin-cutover-evidence` tag preserves the baseline and post-cutover FIX reports, books, reconciliation, commands, and both terminal-report orders. Open the HTML from that tagged checkout to use the illustration with its evidence links. [Run manifests](https://github.com/lehajamb/sorx/tree/mockx-verdin-cutover-evidence/tests/exchange_mockx/evidence) · [Exchange illustration](https://github.com/lehajamb/sorx/blob/mockx-verdin-cutover-evidence/doc/issue15-final-result.html)
