"""Run both split report orders: python report_order.py --runner PATH --output NEW_DIR."""

import argparse
import asyncio
import configparser
import json
from pathlib import Path
import struct
from unittest.mock import patch

import run


def terminal_reports(journal):
    """Read filled ExecutionReportObserved records from complete v2 journal batches."""
    data = journal.read_bytes()
    if data[:8] != b"SORXJNL1":
        raise ValueError("unexpected SORX journal header")
    offset = struct.unpack_from(">I", data, 8)[0]
    reports = []
    while offset + 32 <= len(data):
        magic, size, _, _, _, count, _ = struct.unpack_from(">8sIHHQII", data, offset)
        if magic != b"SORXBCH1" or size < 60:
            raise ValueError("unexpected SORX journal batch")
        if offset + size > len(data):
            break  # Concurrent append.
        if data[offset + size - 28:offset + size - 20] != b"SORXCMT1":
            raise ValueError("missing SORX journal commit marker")
        pos = offset + 32
        for _ in range(count):
            length, kind, version, _, _, ingress, _, _ = struct.unpack_from(">IHHQQQII", data, pos)
            if kind == 9:  # ExecutionReportObserved
                if version != 2:
                    raise ValueError(f"unsupported ExecutionReportObserved version: {version}")
                p = pos + 40
                _, venue, epoch = struct.unpack_from(">QIQ", data, p)
                p += 20
                ids = []
                for _ in range(3):  # wire order, execution and optional durable report key
                    n = struct.unpack_from(">I", data, p)[0]
                    ids.append(data[p + 4:p + 4 + n].decode("ascii"))
                    p += 4 + n
                if data[p:p + 2] == bytes((1, 3)):  # Trade, Filled
                    reports.append(dict(venue={1: "A", 2: "B"}[venue], session=epoch,
                                        ClOrdID=ids[0], ExecID=ids[1], ingress=ingress))
            pos += length
        offset += size
    return reports


async def forward(reader, writer):
    while data := await reader.read(65536):
        writer.write(data)
        await writer.drain()


async def gated_reports(exchange, client, first, journal):
    while True:
        # Preserve the original FIX frame, including BodyLength and CheckSum.
        begin = await exchange.readuntil(b"\x01")
        length = await exchange.readuntil(b"\x01")
        if begin != b"8=FIX.4.4\x01" or not length.startswith(b"9="):
            raise ValueError("unexpected MockX FIX framing")
        body = await exchange.readexactly(int(length[2:-1]))
        checksum = await exchange.readuntil(b"\x01")
        if body.startswith(b"35=8\x01"):
            async with asyncio.timeout(12):
                while not any(r["venue"] == first for r in terminal_reports(journal)):
                    await asyncio.sleep(.01)
        client.write(begin + length + body + checksum)
        await client.drain()


async def ordered_split(args, first, directory):
    second = "B" if first == "A" else "A"
    upstream = None
    errors = []

    async def relay(reader, writer):
        try:
            exchange, sender = await asyncio.open_connection(*upstream)
            async with asyncio.TaskGroup() as group:
                outgoing = group.create_task(forward(reader, sender))
                try:
                    await gated_reports(exchange, writer, first, directory / "sorx.journal")
                except asyncio.IncompleteReadError as eof:
                    if eof.partial:
                        raise
                finally:
                    outgoing.cancel()
                    sender.close()
        except Exception as error:
            errors.append(error)
        finally:
            writer.close()

    # Keep run.py's setup, Compose isolation, book capture, reconciliation and teardown.
    # Override only the destination of the second venue's host FIX connection.
    prepare = run.host_sessions
    async with await asyncio.start_server(relay, "127.0.0.1", 0) as listener:
        def prepare_gated(mockx, target, letters, case):
            nonlocal upstream
            prepare(mockx, target, letters, case)
            path = target / f"{second}.cfg"
            cfg = configparser.ConfigParser(interpolation=None)
            cfg.optionxform = str
            cfg.read(path)
            session = cfg["SESSION"]
            upstream = session["SocketConnectHost"], session.getint("SocketConnectPort")
            session["SocketConnectHost"] = "127.0.0.1"
            session["SocketConnectPort"] = str(listener.sockets[0].getsockname()[1])
            with path.open("w", encoding="utf-8") as file:
                cfg.write(file, space_around_delimiters=False)

        with patch.object(run, "host_sessions", prepare_gated):
            try:
                await asyncio.to_thread(run.run_case, args, directory)
            finally:
                if errors:
                    raise RuntimeError("FIX relay failed") from errors[0]

    result = json.loads((directory / "reconciliation.log").read_text())
    observed = terminal_reports(directory / "sorx.journal")
    expected = {w["venue"]: (w["ClOrdID"], w["reports"][-1]["17"]) for w in result["wire"]}
    if [r["venue"] for r in observed] != [first, second] or any(
        (r["ClOrdID"], r["ExecID"]) != expected[r["venue"]] for r in observed
    ):
        raise ValueError(f"journal ingress order or terminal FIX identities disagree: {observed}")
    run.write_json(directory / "terminal-order.json", observed)
    return {k: result[k] for k in ("parents", "children", "economics")}


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--mockx", type=Path, default=run.ROOT.parent / "mockx")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.case = "split"
    args.runner = args.runner.resolve(strict=True)
    args.mockx = args.mockx.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    results = [await ordered_split(args, first, output / f"{first}-first") for first in "AB"]
    if results[0] != results[1]:
        raise ValueError(f"final SORX states or economics depend on arrival order: {results}")
    run.write_json(output / "comparison.json", results[0])
    print("Both journal-confirmed terminal orders produced identical states and economics.")


if __name__ == "__main__":
    asyncio.run(main())
