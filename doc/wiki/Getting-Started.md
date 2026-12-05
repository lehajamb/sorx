# Getting Started

Run these PowerShell commands from the root of the checkout containing this guide. The walkthrough builds the router libraries, runs one protected IOC order across two in-process MockX venues, and validates an appliance configuration offline.

## Configure, build and test

Install the Visual Studio C++ x64 tools, Windows SDK, and a CMake release supporting your generator. The project requires at least CMake 3.20.

```powershell
cmake -S . -B build-wiki -A x64
cmake --build build-wiki --config Release --parallel
ctest --test-dir build-wiki -C Release --output-on-failure
```

Testing is enabled by default. This build includes the demo, `sorxd`, and `sorxctl`. For Linux commands and the optional QuickFIX build, see [Build and Installation](https://github.com/lehajamb/sorx/wiki/Build-and-Installation).

## Run the two-venue example

```powershell
.\build-wiki\Release\sorx_multi_mockx_demo.exe configs\multi_mockx\sorx.yaml
```

Expected transcript:

```text
FEED venue=1 snapshot=FRESH state=LIVE ask=100x4
FEED venue=2 snapshot=FRESH state=LIVE ask=101x6
COMMAND parent=1 intent=IOC qty=10 limit=101 accepted
DECISION parent=1 venue=1 qty=4 limit=100
FIX venue=1 35=D|11=SXN1-1-1|55=ALPHA-A|54=1|38=4|40=2|44=1.00|59=3
DECISION parent=1 venue=2 qty=6 limit=101
FIX venue=2 35=D|11=SXN1-1-2|55=ALPHA-B|54=1|38=6|40=2|44=1.01|59=3
OUTCOME parent=1 state=FILLED filled=10 children=2 risk=0
CHECK deterministic_conservation=PASS
```

The parent requests ten units with protection 101. Venue A supplies four at 100; venue B supplies the remaining six at 101. The profile renders those exact canonical prices as venue FIX decimals. The final outcome accounts for all ten units and releases the risk reservation.

The demo verifies its expected transitions and returns nonzero on a mismatch. Its FIX lines are normalized field-value transcripts, not complete network messages. It feeds normalized events into the real feed engine and runtime, then supplies local acceptance, acknowledgement and fill events in deterministic order.

## Validate a configuration offline

```powershell
.\build-wiki\Release\sorxd.exe --check-config configs\multi_mockx\sorx.yaml
.\build-wiki\Release\sorxctl.exe --check-config configs\appliance\sorx-verdin.yaml
```

Both programs use the same strict YAML v1 loader. Successful validation prints the account, instrument, venue and route counts, and the route-critical SHA-256 digest. The two fixtures describe the in-process demo and the Verdin appliance profile respectively. [Device configuration and CLI](https://github.com/lehajamb/sorx/wiki/Device-Configuration-and-CLI)

## Explore the behavior

The [interactive guide](https://lehajamb.github.io/sorx/) illustrates routing, order ownership and recovery. The [MockX and QuickFIX integration guide](https://github.com/lehajamb/sorx/wiki/MockX-and-QuickFIX-Integration) covers the optional network adapter.
