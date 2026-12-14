"""Run the live sorxd daemon against the pinned cpp_sor MockX exchanges on Docker."""

import argparse
from decimal import Decimal
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from urllib.request import urlopen
import uuid

from build_image import IMAGE, REVISION
from reconcile import LOT, admin_asks, check, read_wire
from run import EXAMPLE, FIXTURE, ROOT, host_sessions, write_json


def render_daemon_yaml(directory: Path, letters: str) -> Path:
    state_dir = directory / "daemon-state"
    yaml_path = directory / "sorx-daemon.yaml"
    lines = [
        "sorx_version: 1",
        "device_id: sorxd-mockx-acceptance",
        "account_id: sor-demo",
        f"maximum_aggressive_venues: {len(letters)}",
        "maximum_active_parents: 64",
        "execution_dedup_capacity: 4096",
        "completed_child_capacity: 1024",
        "completed_parent_capacity: 1024",
        "ingress_capacity: 1024",
        "risk_generation: 1",
        "",
        "persistence:",
        f"  journal_path: {(state_dir / 'sorx.journal').as_posix()}",
        f"  checkpoint_path: {(state_dir / 'sorx.checkpoint').as_posix()}",
        "  commit_log_slots: 2048",
        "  cancel_reserved_slots: 128",
        "  reconciliation_reserved_slots: 64",
        "",
        "daemon:",
        "  ingress_listen: 127.0.0.1:0",
        "  management_listen: 127.0.0.1:0",
        f"  state_directory: {state_dir.as_posix()}",
        "  shutdown_drain_timeout_ms: 5000",
        "",
        "instruments:",
        "  - id: 1",
        "    symbol: BTC-USDT",
        "    algorithm: price_priority",
        "    allowed: true",
        "    maximum_parent_quantity: 10000",
        "    maximum_child_quantity: 10000",
        "    maximum_parent_notional: 100000000000",
        "    maximum_child_notional: 100000000000",
        "    minimum_price: 1",
        "    maximum_price: 10000000",
        "    maximum_open_parents: 64",
        "    maximum_open_children: 128",
        "    maximum_gross_outstanding: 100000",
        "",
        "venues:",
    ]
    for idx, letter in enumerate(letters, start=1):
        udp_port, glimpse_host, glimpse_port, glimpse_pw = (
            (directory / f"{letter}.md").read_text(encoding="utf-8").splitlines()[:4]
        )
        qf_cfg = (directory / f"{letter}.cfg").as_posix()
        lines.extend([
            f"  - id: {idx}",
            f"    name: {letter}",
            "    admin_state: UP",
            "    risk_allowed: true",
            "    maximum_outstanding: 100000",
            "    market_data_ingress_capacity: 1024",
            "    order_entry_ingress_capacity: 1024",
            "    cancel_egress_capacity: 64",
            "    normal_egress_capacity: 64",
            f"    market_data_channel_id: {idx}",
            "    market_data_profile_id: 1",
            "    order_entry_profile_id: 2",
            "    market_data_profile: MockXITCH",
            f"    market_data_session: M{letter}",
            "    order_entry_profile: MockXFix44Price4Qty3",
            f"    order_entry_session: SOR_{letter}->MOCKX_{letter}",
            "    dictionary_identity: FIX44.xml",
            f"    sender_comp_id: SOR_{letter}",
            f"    target_comp_id: MOCKX_{letter}",
            f"    market_data_endpoint: 127.0.0.1:{udp_port}",
            f"    glimpse_endpoint: {glimpse_host}:{glimpse_port}",
            f"    glimpse_password: {glimpse_pw}",
            f"    quickfix_settings_path: {qf_cfg}",
            f"    order_entry_session_epoch: {idx}",
        ])

    lines.append("")
    lines.append("routes:")
    for idx, letter in enumerate(letters, start=1):
        lines.extend([
            "  - instrument_id: 1",
            f"    venue_id: {idx}",
            "    wire_symbol: BTC-USDT",
            "    market_data_locate: 1",
            "    price_numerator: 1",
            "    price_denominator: 1",
            "    quantity_numerator: 1",
            "    quantity_denominator: 1",
            "    aggressive_ioc: true",
            "    passive_gtc: true",
            "    allocation_cap: 100",
            f"    aggressive_priority: {idx}",
            f"    passive_priority: {idx}",
            "    configured_latency_ns: 1",
        ])
    yaml_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return yaml_path


def verify_lifecycle_reconciliation(directory: Path) -> dict:
    # After Phase 1 (split 7 -> B:4 [99x3, 100x1], A:2 [100x2] + passive GTC 2 @ 95
    # rested & canceled) and Phase 2 (restart + 1 lot @ 102 -> A:1 [102x1]):
    # - Venue B book must be completely empty (bids == [], asks == []).
    # - Venue A book must have bids == [] (passive GTC order canceled cleanly on
    #   exchange) and asks == {102: 8}.
    asks_a = admin_asks(directory / "book-A-after.json")
    asks_b = admin_asks(directory / "book-B-after.json")
    check(asks_a == {Decimal(102): Decimal(8)}, f"unexpected post-lifecycle Venue A asks: {asks_a}")
    check(asks_b == {}, f"unexpected post-lifecycle Venue B asks: {asks_b}")
    orders, reports = read_wire(directory)
    # 4 wire NewOrderSingle (35=D) messages total:
    # Phase 1 split (A + B), Phase 1 passive GTC (A), Phase 2 post-restart IOC (A).
    check(len(orders) == 4, f"expected 4 wire NewOrderSingle messages across lifecycle, got {len(orders)}")
    checkpoint = directory / "daemon-state" / "sorx.checkpoint"
    journal = directory / "daemon-state" / "sorx.journal"
    check(checkpoint.exists() and checkpoint.stat().st_size > 0, "missing flushed sorx.checkpoint")
    check(journal.exists() and journal.stat().st_size > 0, "missing durable sorx.journal")
    return {
        "case": "lifecycle",
        "wire_new_orders": len(orders),
        "wire_report_streams": len(reports),
        "book_a_asks_after": {str(k): int(v) for k, v in asks_a.items()},
        "book_b_asks_after": {str(k): int(v) for k, v in asks_b.items()},
        "checkpoint_bytes": checkpoint.stat().st_size,
        "journal_bytes": journal.stat().st_size,
    }


def run_daemon_case(args, directory: Path) -> None:
    directory.mkdir(parents=True, exist_ok=False)
    control = directory / "gap-control"
    control.mkdir()
    letters = "A" if args.case == "a" else "AB"
    project = "sorxd-exchange-" + uuid.uuid4().hex[:12]
    commands = directory / "commands.log"

    env = os.environ.copy()
    if args.quickfix_bin is not None:
        env["PATH"] = str(args.quickfix_bin) + os.pathsep + env.get("PATH", "")

    def run(argv, log=None, timeout=120):
        argv = list(map(str, argv))
        line = subprocess.list2cmdline(argv)
        with commands.open("a", encoding="utf-8") as transcript:
            print(line, file=transcript)
        print(line, flush=True)
        if log is None:
            subprocess.run(argv, check=True, timeout=timeout, env=env)
        else:
            path = directory / log
            try:
                with path.open("wb") as stream:
                    subprocess.run(
                        argv,
                        cwd=directory,
                        stdout=stream,
                        stderr=subprocess.STDOUT,
                        check=True,
                        timeout=timeout,
                        env=env,
                    )
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                print(
                    f"{path}\n"
                    + "\n".join(path.read_text(errors="replace").splitlines()[-20:]),
                    file=sys.stderr,
                    flush=True,
                )
                raise

    actual = subprocess.check_output(
        ["git", "-C", str(args.mockx), "rev-parse", "HEAD"], text=True
    ).strip()
    if actual != REVISION:
        raise ValueError(f"Expected MockX {REVISION}, found {actual}")
    run([
        "git", "-C", args.mockx, "diff", "--exit-code", REVISION, "--",
        EXAMPLE.as_posix(), "configs/FIX44.xml",
    ])

    host_case = "gap" if args.case == "gap" else ("a" if args.case == "a" else "split")
    host_sessions(args.mockx, directory, letters, host_case)
    yaml_path = render_daemon_yaml(directory, letters)

    # Validate offline --check-config on the generated live config first!
    run([args.sorxd, "--check-config", yaml_path], "check-config.log", timeout=15)

    services = {
        name: {"image": IMAGE}
        for name in [
            "venue-a",
            "venue-b",
            "venue-a-mold-relay",
            "venue-b-mold-relay",
            "seed-books",
        ]
    }
    if args.case == "a":
        services["seed-books"].update({
            "entrypoint": ["python", "/fixture/seed_a.py"],
            "command": [],
            "volumes": [f"{FIXTURE.as_posix()}:/fixture:ro"],
        })
    if args.case == "gap":
        services["venue-a-mold-relay"].update({
            "entrypoint": ["python", "-u", "/fixture/gap_relay.py"],
            "command": [],
            "restart": "no",
            "ports": ["127.0.0.1:18102:18102"],
            "volumes": [
                f"{FIXTURE.as_posix()}:/fixture:ro",
                f"{control.as_posix()}:/gap-control",
            ],
        })
    override = directory / "compose.override.json"
    write_json(override, {"services": services})
    compose = [
        "docker", "compose", "-p", project,
        "-f", args.mockx / EXAMPLE / "docker-compose.yml",
        "-f", override,
    ]

    with args.sorxd.open("rb") as d_bin, args.client.open("rb") as c_bin:
        write_json(directory / "daemon-identity.json", {
            "sorxd_path": str(args.sorxd),
            "sorxd_sha256": hashlib.file_digest(d_bin, "sha256").hexdigest(),
            "client_path": str(args.client),
            "client_sha256": hashlib.file_digest(c_bin, "sha256").hexdigest(),
        })

    def books(stage: str) -> None:
        for letter in letters:
            port = 8101 if letter == "A" else 8102
            with urlopen(f"http://127.0.0.1:{port}/book/BTC-USDT", timeout=5) as response:
                write_json(directory / f"book-{letter}-{stage}.json", json.load(response))

    ready_path = directory / "ready.json"

    def launch_sorxd(log_name: str):
        ready_path.unlink(missing_ok=True)
        log_file = (directory / log_name).open("wb")
        argv = [str(args.sorxd), "--config", str(yaml_path), "--ready-file", str(ready_path)]
        line = subprocess.list2cmdline(argv)
        with commands.open("a", encoding="utf-8") as transcript:
            print(line, file=transcript)
        print(line, flush=True)
        proc = subprocess.Popen(
            argv,
            cwd=directory,
            stdout=log_file,
            stderr=subprocess.STDOUT,
            env=env,
        )
        return proc, log_file

    def stop_sorxd(proc, log_file, log_name: str, expect_clean: bool = True) -> None:
        try:
            rc = proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)
            log_file.close()
            raise RuntimeError(f"sorxd did not exit cleanly ({log_name})")
        finally:
            if not log_file.closed:
                log_file.close()
        if expect_clean and rc != 0:
            tail = "\n".join(
                (directory / log_name).read_text(errors="replace").splitlines()[-20:]
            )
            raise RuntimeError(f"sorxd exited with code {rc} ({log_name}):\n{tail}")

    try:
        relays = [f"venue-{letter.lower()}-mold-relay" for letter in letters]
        run([*compose, "up", "-d", "--wait", "--wait-timeout", "80", "--no-build", *relays])
        run([*compose, "run", "--rm", "--no-deps", "-T", "seed-books"], "seed.log")
        books("before")
        try:
            if args.case == "lifecycle":
                proc1, log1 = launch_sorxd("sorxd-run1.log")
                try:
                    run([args.client, "lifecycle-phase1", directory], "lifecycle-phase1.log", timeout=120)
                finally:
                    stop_sorxd(proc1, log1, "sorxd-run1.log", expect_clean=False)
                if proc1.returncode != 0:
                    raise RuntimeError(f"sorxd run 1 exited with {proc1.returncode}")

                # Brief pause so MockX acceptor registers clean TCP disconnect before
                # run 2 reconnects with continued QuickFIX FileStore sequence numbers.
                time.sleep(0.5)

                proc2, log2 = launch_sorxd("sorxd-run2.log")
                try:
                    run([args.client, "lifecycle-phase2", directory], "lifecycle-phase2.log", timeout=120)
                finally:
                    stop_sorxd(proc2, log2, "sorxd-run2.log", expect_clean=False)
                if proc2.returncode != 0:
                    raise RuntimeError(f"sorxd run 2 exited with {proc2.returncode}")
            else:
                proc, log_stream = launch_sorxd("sorxd.log")
                client_ok = False
                try:
                    run([args.client, args.case, directory], "runner.log", timeout=120)
                    client_ok = True
                finally:
                    if not client_ok and proc.poll() is None:
                        proc.terminate()
                    stop_sorxd(proc, log_stream, "sorxd.log", expect_clean=client_ok)
        finally:
            books("after")
            for letter in letters:
                venue = f"venue-{letter.lower()}"
                remote = f"/opt/mockx/examples/cpp_sor/runtime/{venue}-server-log"
                run([*compose, "cp", f"{venue}:{remote}", directory / venue])

        if args.case == "lifecycle":
            summary = verify_lifecycle_reconciliation(directory)
            write_json(directory / "reconciliation.json", summary)
        else:
            run([sys.executable, FIXTURE / "reconcile.py", args.case, directory], "reconciliation.log")
    finally:
        try:
            run([*compose, "logs", "--no-color"], "exchange.log")
        finally:
            run([*compose, "down", "--volumes", "--timeout", "8"])
    print(f"PASS daemon:{args.case}   evidence in {directory}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", choices=["a", "split", "gap", "lifecycle"], default="split")
    parser.add_argument("--mockx", type=Path, default=ROOT.parent / "mockx")
    parser.add_argument("--sorxd", type=Path, required=True)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--quickfix-bin", type=Path, default=None)
    parser.add_argument("--output", type=Path, required=True, help="new directory for this case")
    parsed = parser.parse_args()
    parsed.mockx = parsed.mockx.resolve(strict=True)
    parsed.sorxd = parsed.sorxd.resolve(strict=True)
    parsed.client = parsed.client.resolve(strict=True)
    if parsed.quickfix_bin is not None:
        parsed.quickfix_bin = parsed.quickfix_bin.resolve(strict=True)
    run_daemon_case(parsed, parsed.output.resolve())
