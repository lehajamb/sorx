"""Run embedded SORX against the pinned cpp_sor exchanges on Docker Desktop."""

import argparse
import configparser
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from urllib.request import urlopen
import uuid

from build_image import IMAGE, REVISION


FIXTURE = Path(__file__).resolve().parent
ROOT = FIXTURE.parents[1]
EXAMPLE = Path("examples/cpp_sor")


def text_at(mockx, name):
    return subprocess.check_output(
        ["git", "-C", str(mockx), "show", f"{REVISION}:{name}"], text=True
    )


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def host_sessions(mockx, directory, letters, case):
    defaults, *sections = text_at(mockx, "examples/cpp_sor/sor.cfg").split("[SESSION]")
    for letter in letters:
        (session,) = [s for s in sections if f"VenueID={letter}" in s.splitlines()]
        cfg = configparser.ConfigParser(interpolation=None)
        cfg.optionxform = str
        cfg.read_string(defaults + "[SESSION]" + session)
        cfg["DEFAULT"]["DataDictionary"] = (mockx / "configs/FIX44.xml").as_posix()
        for key, subdir in [("FileStorePath", "store"), ("FileLogPath", "log")]:
            path = directory / f"{letter}-{subdir}"
            path.mkdir()
            cfg["DEFAULT"][key] = path.as_posix()
        with (directory / f"{letter}.cfg").open("w", encoding="utf-8") as file:
            cfg.write(file, space_around_delimiters=False)
        venue = cfg["SESSION"]
        # These are published demo credentials in the pinned venue YAML.
        password = os.getenv(venue["GlimpsePasswordEnv"], f"SECRET_{letter}")
        port = "18102" if case == "gap" and letter == "A" else venue["GlimpsePort"]
        (directory / f"{letter}.md").write_text(
            "\n".join([venue["ItchPort"], venue["GlimpseHost"], port, password, ""]),
            encoding="utf-8",
        )


def run_case(args, directory):
    directory.mkdir(parents=True, exist_ok=False)
    control = directory / "gap-control"
    control.mkdir()
    letters = "A" if args.case == "a" else "AB"
    project = "sorx-exchange-" + uuid.uuid4().hex[:12]
    commands = directory / "commands.log"

    def run(argv, log=None, timeout=120):
        argv = list(map(str, argv))
        line = subprocess.list2cmdline(argv)
        with commands.open("a", encoding="utf-8") as transcript:
            print(line, file=transcript)
        print(line, flush=True)
        if log is None:
            subprocess.run(argv, check=True, timeout=timeout)
        else:
            path = directory / log
            try:
                with path.open("wb") as stream:
                    subprocess.run(argv, cwd=directory, stdout=stream, stderr=subprocess.STDOUT,
                                   check=True, timeout=timeout)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                print(f"{path}\n" + "\n".join(path.read_text(errors="replace").splitlines()[-15:]),
                      file=sys.stderr, flush=True)
                raise

    actual = subprocess.check_output(["git", "-C", str(args.mockx), "rev-parse", "HEAD"], text=True).strip()
    if actual != REVISION:
        raise ValueError(f"Expected MockX {REVISION}, found {actual}")
    run(["git", "-C", args.mockx, "diff", "--exit-code", REVISION, "--", EXAMPLE.as_posix(), "configs/FIX44.xml"])
    host_sessions(args.mockx, directory, letters, args.case)
    services = {name: {"image": IMAGE} for name in
                ["venue-a", "venue-b", "venue-a-mold-relay", "venue-b-mold-relay", "seed-books"]}
    if args.case == "a":
        services["seed-books"].update({
            "entrypoint": ["python", "/fixture/seed_a.py"], "command": [],
            "volumes": [f"{FIXTURE.as_posix()}:/fixture:ro"],
        })
    if args.case == "gap":
        services["venue-a-mold-relay"].update({
            "entrypoint": ["python", "-u", "/fixture/gap_relay.py"], "command": [],
            "restart": "no", "ports": ["127.0.0.1:18102:18102"],
            "volumes": [f"{FIXTURE.as_posix()}:/fixture:ro", f"{control.as_posix()}:/gap-control"],
        })
    override = directory / "compose.override.json"
    write_json(override, {"services": services})
    compose = ["docker", "compose", "-p", project, "-f", args.mockx / EXAMPLE / "docker-compose.yml",
               "-f", override]
    run(["docker", "image", "inspect", IMAGE, "--format", "{{.Id}} {{json .Config.Labels}}"], "image.log")
    run(["git", "-C", ROOT, "rev-parse", "HEAD"], "sorx-revision.log")
    run(["git", "-C", ROOT, "status", "--short"], "sorx-status.log")
    run(["git", "-C", args.mockx, "rev-parse", "HEAD"], "mockx-revision.log")
    with args.runner.open("rb") as binary:
        write_json(directory / "runner-identity.json", {
            "path": str(args.runner), "sha256": hashlib.file_digest(binary, "sha256").hexdigest(),
        })

    def books(stage):
        for letter in letters:
            port = 8101 if letter == "A" else 8102
            with urlopen(f"http://127.0.0.1:{port}/book/BTC-USDT", timeout=5) as response:
                write_json(directory / f"book-{letter}-{stage}.json", json.load(response))

    try:
        relays = [f"venue-{letter.lower()}-mold-relay" for letter in letters]
        run([*compose, "up", "-d", "--wait", "--wait-timeout", "80", "--no-build", *relays])
        run([*compose, "run", "--rm", "--no-deps", "-T", "seed-books"], "seed.log")
        books("before")
        try:
            run([args.runner, args.case, directory], "runner.log", timeout=120)
        finally:
            books("after")
            for letter in letters:
                venue = f"venue-{letter.lower()}"
                remote = f"/opt/mockx/examples/cpp_sor/runtime/{venue}-server-log"
                run([*compose, "cp", f"{venue}:{remote}", directory / venue])
        run([sys.executable, FIXTURE / "reconcile.py", args.case, directory], "reconciliation.log")
    finally:
        try:
            run([*compose, "logs", "--no-color"], "exchange.log")
        finally:
            run([*compose, "down", "--volumes", "--timeout", "8"])
    print(f"PASS {args.case}   evidence in {directory}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", choices=["a", "split", "gap"], default="split")
    parser.add_argument("--mockx", type=Path, default=ROOT.parent / "mockx")
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="new directory for this case")
    args = parser.parse_args()
    args.mockx = args.mockx.resolve(strict=True)
    args.runner = args.runner.resolve(strict=True)
    run_case(args, args.output.resolve())
