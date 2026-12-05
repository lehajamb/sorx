# Device configuration and CLI

In the checkout containing this guide, both `sorxd` and `sorxctl` validate strict SORX v1 YAML offline. Run these commands from the repository root after the Windows [Getting Started](https://github.com/lehajamb/sorx/wiki/Getting-Started) build.

```powershell
.\build-wiki\Release\sorxd.exe --help
.\build-wiki\Release\sorxctl.exe --version
.\build-wiki\Release\sorxd.exe --check-config configs\appliance\sorx-verdin.yaml
.\build-wiki\Release\sorxctl.exe --check-config configs\multi_mockx\sorx.yaml
```

## Choose a fixture

| File | Purpose |
|---|---|
| `configs/multi_mockx/sorx.yaml` | Two-venue fixture used by the in-process routing demo. |
| `configs/appliance/sorx-verdin.yaml` | Appliance profile with persistence paths, ring capacity and daemon endpoints for the Verdin device. |

Successful validation reports `sorx_version`, account ID, instrument, venue and route counts, and `route_critical_sha256`. Validation checks the configuration offline. Starting venue sessions and activating the router require separate runtime support.

## Interpret the exit status

| Code | Meaning |
|---|---|
| `0` | Help, version or successful configuration validation. |
| `2` | The loader could not read or validate the supplied YAML. Diagnostics identify the file and applicable field or line. |
| `64` | Unsupported arguments. |
| `78` | The executable was invoked without arguments and declined runtime activation. |

## Historical configuration

The November 2026 source used DeviceConfig v2 and a legacy INI migration command. Its configuration and CLI behavior are recorded in the [historical DeviceConfig fixture](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/configs/appliance/sorx-device-v2.yaml) and [CLI implementation at 3234de9](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/src/appliance/app_main.cpp).
