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

## Configure forwarding

The embedded forwarding core reads the instrument's `algorithm` at startup. Use `price_priority` for protected price-first routing or `adaptive` for routing with validated per-order ranking evidence. Omitting `algorithm` keeps the instrument's configured routes visible to management. An order for that instrument receives `AlgorithmUnassigned` and creates zero children. Venue readiness, market data and order-entry state determine eligibility for each decision.

| Optional root field | Default | Storage reserved at startup |
|---|---:|---|
| `maximum_active_parents` | 128 | Active parent slots. Supported range 1–4096. |
| `execution_dedup_capacity` | 8192 | Entries for execution identities scoped to the venue and session. Requires at least one entry. |
| `completed_child_capacity` | 8192 | Completed children retained across parent revisions and terminal orders. |
| `completed_parent_capacity` | 4096 | Retained terminal parent identities for idempotent retries. |
| `audit_payload_bytes` | 65536 | Startup buffer for one canonical input payload, from 1 byte to 64 MiB. |

Active slots can admit new orders after terminal ownership moves into the configured history. Completed receipts retain the original request and child identities. If history cannot retain an entire receipt, admission returns a capacity error before creating a child. Parent IDs may arrive out of numeric order.

These settings and algorithm assignments participate in the route-critical configuration hash.

## Interpret the exit status

| Code | Meaning |
|---|---|
| `0` | Help, version or successful configuration validation. |
| `2` | The loader could not read or validate the supplied YAML. Diagnostics identify the file and applicable field or line. |
| `64` | Unsupported arguments. |
| `78` | The executable was invoked without arguments and declined runtime activation. |

## Historical configuration

The November 2026 source used DeviceConfig v2 and a legacy INI migration command. Its configuration and CLI behavior are recorded in the [historical DeviceConfig fixture](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/configs/appliance/sorx-device-v2.yaml) and [CLI implementation at 3234de9](https://github.com/lehajamb/sorx/blob/3234de923d6497b9a119c80485a717ac24d4e6fe/src/appliance/app_main.cpp).
