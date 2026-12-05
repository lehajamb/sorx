# Build and Installation

These commands apply to the checkout containing this guide. Run them from the repository root with CMake 3.20 or newer and a C++20 compiler.

## Choose a configuration

| Option | Default | Effect |
|---|---|---|
| `BUILD_TESTING` | `ON` | Build and register the CTest suite, including the two-venue demo acceptance test and installed-package consumer. |
| `SORX_ENABLE_QUICKFIX` | `OFF` | Build the QuickFIX session adapter and concrete MockX venue runtime. With testing enabled, also build the QuickFIX-specific tests. |

Both configurations build `sorxd`, `sorxctl`, and the in-process `sorx_multi_mockx_demo`. You can turn off testing and still run all three. The demo uses the checked-in fixtures and needs no external MockX service.

## Windows

The checked-in presets use Visual Studio 18 2026 and x64. Use a CMake version supporting that generator.

```powershell
cmake --preset msvc-dependency-free
cmake --build --preset msvc-dependency-free-build
ctest --preset msvc-dependency-free-test
```

The Release executables are in `build\dependency-free-msvc\Release`. For an explicit Windows build using `build-wiki`, see [Getting Started](https://github.com/lehajamb/sorx/wiki/Getting-Started).

## Linux

```bash
cmake -S . -B build-wiki-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-wiki-linux --parallel
ctest --test-dir build-wiki-linux --output-on-failure
./build-wiki-linux/sorx_multi_mockx_demo configs/multi_mockx/sorx.yaml
./build-wiki-linux/sorxctl --check-config configs/appliance/sorx-verdin.yaml
```

## Optional QuickFIX

Install QuickFIX C++ for the compiler and architecture used by SORX. On Windows, set the installation prefix before running the full-acceptance preset.

```powershell
$env:SORX_QUICKFIX_PREFIX = 'C:\path\to\quickfix-install'
cmake --preset msvc-full-acceptance
cmake --build --preset msvc-full-acceptance-build
ctest --preset msvc-full-acceptance-test
```

On Linux, set `SORX_QUICKFIX_PREFIX` to the installation prefix and use a separate build directory.

```bash
cmake -S . -B build-wiki-quickfix -DCMAKE_BUILD_TYPE=Release -DSORX_ENABLE_QUICKFIX=ON -DCMAKE_PREFIX_PATH="$SORX_QUICKFIX_PREFIX"
cmake --build build-wiki-quickfix --parallel
ctest --test-dir build-wiki-quickfix --output-on-failure
```

## Install and consume the package

After building the Windows preset, install to a local prefix.

```powershell
cmake --install build/dependency-free-msvc --config Release --prefix build/wiki-install
```

The install includes headers, libraries, CMake package files, the appliance YAML fixture, and both CLI programs in `bin`. Run the demo directly from the build directory.

A consumer can link the runtime and MockX profiles using the exported targets.

```cmake
cmake_minimum_required(VERSION 3.20)
project(sorx_consumer LANGUAGES CXX)
find_package(sorx 0.2 CONFIG REQUIRED)
add_executable(sorx_consumer main.cpp)
target_link_libraries(sorx_consumer PRIVATE sorx::runtime sorx::adapters)
```

Pass the install prefix in `CMAKE_PREFIX_PATH` when configuring the consumer. The package exports `sorx::core`, `sorx::runtime`, and `sorx::adapters`. A QuickFIX-enabled build also exports `sorx::quickfix` and requires QuickFIX on the consumer's search path.

For the earlier build matrix and its CI results, see the historical evidence for [revision 3234de9](https://github.com/lehajamb/sorx/wiki/Testing-and-Troubleshooting#evidence-for-the-pinned-source).
