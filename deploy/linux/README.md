# SORX fixed-image inputs

These files are image-build inputs, not a script that mutates an arbitrary
host. The production image builder renders CPU IDs, PCI identities, hugepage
counts, firmware digests, and service credentials from the signed hardware
profile selected by Phase 0.

The systemd files in the adjacent directory are supervision blueprints.
`sorxd --config <path> [--ready-file <path>]` runs the portable unified router
daemon (SOBP v1 northbound ingress, loopback `SRXM` v1 management IPC,
exclusive journal/WAL locking, recovery-only startup reconciliation, optional
Linux `sched_setaffinity` / `SO_BUSY_POLL` tuning, and MockX venue sessions),
while `sorxctl` remains offline `--check-config` only until `#18` lands. An
appliance image build must still not enable `sorx.target` for production
trading until target-qualified persistence/network backends and hardware
readiness verification are completed (`docs/HARDWARE_QUALIFICATION.md`).

The checked-in command line assumes a provisional single-socket 16-physical-
core topology: CPUs 2–13 are isolated and CPUs 0–1/14–15 are housekeeping.
It must not be shipped unchanged on another topology. Target platform
attestation (`sorx::platform::evaluate_readiness`, archived on
`v0.2.0-experimental-archive` pending hardware qualification) is not active in
portable builds.

Image qualification must additionally verify locked and prefaulted hugepages,
SMT state, performance governor and C-state bounds, IRQ placement, NUMA-local
NIC/recorder/NVMe memory, PTP/PPS lock, secure/measured boot, signed FPGA and
firmware identities, redundant power, and the recorded bare-metal latency and
power-pull evidence. These static files cannot establish any of those facts.
