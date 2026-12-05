"""Venue A's exchange-backed MoldUDP64 gap and GLIMPSE recovery fixture."""

import asyncio
import contextlib
import json
from pathlib import Path
import socket
import struct
import sys
import threading

# The pinned MockX image runs in /opt/mockx and ships the reference FIX seeder.
sys.path.insert(0, str(Path.cwd()))
from examples.cpp_sor.seed_books import FixOrder, QuickFixSeedDriver
from mockx.soupbintcp_transport import encode_packet, read_packet


CONTROL = Path("/gap-control")
MOLD = struct.Struct(">10sQH")


def extra_asks(dropped):
    driver = QuickFixSeedDriver("examples/cpp_sor/seed_books_docker.cfg")
    try:
        driver.start()
        if not driver.wait_for_sessions(("SEED_A",), 20):
            raise RuntimeError("SEED_A logon timed out")
        # Send the second order only after the relay drops the first order's
        # update. A publisher that batches updates still emits two datagrams.
        for price in ("104", "105"):
            order = FixOrder("SEED_A", f"GAP-A-{price}", "BTC-USDT", "SELL",
                             "0.001", price, "GTC")
            driver.submit((order,))
            driver.wait_for_new((order.cl_ord_id,), 10)
            if price == "104" and not dropped.wait(10):
                raise RuntimeError("no A MoldUDP64 update received for the first seed")
    finally:
        driver.stop()


class GapRelay:
    def __init__(self):
        self.dropped = threading.Event()
        self.seeded = asyncio.Event()
        self.forwarded = asyncio.Event()
        self.evidence = {"snapshot_cuts": []}

    def record(self, **fields):
        self.evidence.update(fields)
        tmp = CONTROL / "gap-evidence.tmp"
        tmp.write_text(json.dumps(self.evidence, indent=2) + "\n", encoding="utf-8")
        tmp.replace(CONTROL / "gap-evidence.json")
        print("A gap:", json.dumps(fields), flush=True)

    async def seed_on_request(self):
        arm = CONTROL / "arm"
        while not arm.exists():
            await asyncio.sleep(.025)
        cut = int(arm.read_text(encoding="ascii").strip())
        if not self.evidence["snapshot_cuts"] or cut < self.evidence["snapshot_cuts"][-1]:
            raise ValueError(f"runner armed without a current LIVE cut: {cut}")
        self.record(armed_sequence=cut)
        await asyncio.to_thread(extra_asks, self.dropped)
        self.record(seeds_acknowledged=True)
        self.seeded.set()

    async def relay_mold(self):
        loop = asyncio.get_running_loop()
        target = (socket.gethostbyname("host.docker.internal"), 18100)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
            receiver.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            receiver.bind(("", 18100))
            receiver.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                                socket.inet_aton("239.192.10.1") + bytes(4))
            receiver.setblocking(False)
            while True:
                data = await loop.sock_recv(receiver, 65535)
                session, first, count = MOLD.unpack_from(data)
                armed = self.evidence.get("armed_sequence")
                if armed is not None and count not in (0, 0xffff) and first >= armed:
                    if "dropped_first" not in self.evidence:
                        if first != armed:
                            raise ValueError(f"source gap before planned drop: {armed} to {first}")
                        self.record(session=session.decode("ascii").strip(),
                                    dropped_first=first, dropped_count=count)
                        self.dropped.set()
                        continue
                    if not self.forwarded.is_set():
                        end = self.evidence["dropped_first"] + self.evidence["dropped_count"]
                        if first != end:
                            raise ValueError(f"unexpected next data packet: {first} instead of {end}")
                        sender.sendto(data, target)
                        self.record(forwarded_first=first, forwarded_count=count)
                        self.forwarded.set()
                        continue
                sender.sendto(data, target)

    async def proxy_glimpse(self, reader, writer):
        upstream = None
        upload = None
        try:
            if "dropped_first" in self.evidence:
                self.record(held_recovery=True)
                (CONTROL / "held").touch()
                async with asyncio.timeout(90):
                    await self.seeded.wait()
                    await self.forwarded.wait()
                    while not (CONTROL / "release").exists():
                        await asyncio.sleep(.025)
                self.record(released_recovery=True)
            remote_reader, upstream = await asyncio.open_connection("venue-a", 18101)

            async def copy_login():
                while data := await reader.read(8192):
                    upstream.write(data)
                    await upstream.drain()

            upload = asyncio.create_task(copy_login())
            while True:
                frame = await read_packet(remote_reader)
                if frame.packet_type == b"S" and frame.payload[:1] == b"G":
                    if len(frame.payload) != 21:
                        raise ValueError("invalid native GLIMPSE cut")
                    cut = int(frame.payload[1:])
                    self.record(snapshot_cuts=[*self.evidence["snapshot_cuts"], cut])
                    if self.forwarded.is_set():
                        end = self.evidence["forwarded_first"] + self.evidence["forwarded_count"]
                        if cut < end:
                            raise ValueError(f"recovery cut {cut} precedes live sequence {end}")
                writer.write(encode_packet(frame.packet_type, frame.payload))
                await writer.drain()
                if frame.packet_type == b"Z":
                    break
        finally:
            if upload is not None:
                upload.cancel()
                await asyncio.gather(upload, return_exceptions=True)
            for stream in (writer, upstream):
                if stream is not None:
                    stream.close()
                    with contextlib.suppress(ConnectionError):
                        await stream.wait_closed()


async def main():
    relay = GapRelay()
    async with asyncio.TaskGroup() as tasks:
        server = await asyncio.start_server(
            lambda r, w: tasks.create_task(relay.proxy_glimpse(r, w)), "0.0.0.0", 18102)
        async with server:
            tasks.create_task(relay.relay_mold())
            tasks.create_task(relay.seed_on_request())
            await server.serve_forever()


if __name__ == "__main__":
    asyncio.run(main())
