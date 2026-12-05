# Getting Started

Run these PowerShell commands from the root of the checkout containing this guide. The walkthrough builds the router libraries, exercises the forwarding tests, and validates an appliance configuration offline.

## Configure, build and test

Install the Visual Studio C++ x64 tools, Windows SDK, and a CMake release supporting your generator. The project requires at least CMake 3.20.

```powershell
cmake -S . -B build-wiki -A x64
cmake --build build-wiki --config Release --parallel
ctest --test-dir build-wiki -C Release --output-on-failure
```

Testing is enabled by default. This build includes `sorxd`, `sorxctl` and the portable tests. For Linux commands and the optional QuickFIX build, see [Build and Installation](https://github.com/lehajamb/sorx/wiki/Build-and-Installation).

## Run the exchange fixture

With Docker and QuickFIX installed, run the [exchange-backed cases](https://github.com/lehajamb/sorx/tree/main/tests/exchange_mockx). The protected seven-lot IOC fills three lots at 99 and three at 100. One lot remains unrouted. Compare the captured venue reports with the terminal parent and child reservations in the evidence directory.

## Validate a configuration offline

```powershell
.\build-wiki\Release\sorxd.exe --check-config configs\multi_mockx\sorx.yaml
.\build-wiki\Release\sorxctl.exe --check-config configs\appliance\sorx-verdin.yaml
```

Both programs use the same strict YAML v1 loader. Successful validation prints the account, instrument, venue and route counts, and the route-critical SHA-256 digest. The two fixtures describe the two-venue test configuration and the Verdin appliance profile respectively. [Device configuration and CLI](https://github.com/lehajamb/sorx/wiki/Device-Configuration-and-CLI)

## Explore the behavior

The [interactive guide](https://lehajamb.github.io/sorx/) illustrates routing, order ownership and recovery. The [MockX and QuickFIX integration guide](https://github.com/lehajamb/sorx/wiki/MockX-and-QuickFIX-Integration) covers the optional network adapter.
