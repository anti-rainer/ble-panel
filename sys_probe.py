"""Exercise sysinfo / services (chunked notify) and service control over BLE.

Usage: python sys_probe.py [passphrase]
"""

import asyncio
import json
import os
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("BT_ADDR", "02:00:05:A2:10:39")
PASS = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("BT_PASS", "410yyds")

AUTH = "c0de2001-0000-1000-8000-00805f9b34fb"
STATUS = "c0de2007-0000-1000-8000-00805f9b34fb"
SYSINFO = "c0de2015-0000-1000-8000-00805f9b34fb"
SERVICES = "c0de2016-0000-1000-8000-00805f9b34fb"
SVC_CTRL = "c0de2017-0000-1000-8000-00805f9b34fb"

status_box = []


def on_status(_c, data):
    if data[0] != 0:
        status_box.append((data[0], bytes(data[2:]).decode("utf-8", "replace")))


class Collector:
    """Accumulate chunked JSON frames: [flags][payload...], flags&1 = last."""

    def __init__(self):
        self.buf = bytearray()
        self.done = asyncio.Event()
        self.chunks = 0

    def feed(self, _c, data):
        b = bytes(data)
        flags = b[0]
        self.buf.extend(b[1:])
        self.chunks += 1
        if flags & 1:
            self.done.set()


async def collect(client, uuid, timeout=20.0):
    col = Collector()
    await client.start_notify(uuid, col.feed)
    try:
        await asyncio.wait_for(col.done.wait(), timeout)
    finally:
        await client.stop_notify(uuid)
    return bytes(col.buf), col.chunks


async def wait_status(timeout=15.0):
    for _ in range(int(timeout * 4)):
        if status_box:
            return status_box[-1]
        await asyncio.sleep(0.25)
    return None


async def main():
    async with BleakClient(ADDR, timeout=35.0) as client:
        print(f"connected mtu={client.mtu_size}")
        await client.start_notify(STATUS, on_status)
        status_box.clear()
        await client.write_gatt_char(AUTH, PASS.encode(), response=True)
        print("auth:", await wait_status())

        print("\n== sysinfo (chunked) ==")
        t0 = time.time()
        raw, n = await collect(client, SYSINFO)
        info = json.loads(raw.decode("utf-8"))
        print(f"  {len(raw)} bytes / {n} chunks in {time.time()-t0:.2f}s")
        print("  host   :", info.get("host"))
        print("  model  :", info.get("model"))
        print("  os     :", info.get("os"))
        print("  kernel :", info.get("kernel"))
        print("  arch   :", info.get("arch"), "| uptime", info.get("uptime"), "s")
        print("  cpu    :", info.get("cpu"))
        print("  mem    :", info.get("mem"))
        print("  swap   :", info.get("swap"))
        print("  disk   :", info.get("disk"))
        print("  thermal:", info.get("thermal"))
        print("  bt     :", info.get("bt"))
        print("  net    :", info.get("net"))

        print("\n== services (chunked) ==")
        t0 = time.time()
        raw, n = await collect(client, SERVICES)
        units = json.loads(raw.decode("utf-8"))["units"]
        print(f"  {len(raw)} bytes / {len(units)} units / {n} chunks in {time.time()-t0:.2f}s")
        for u in units[:10]:
            print(f"    {u['n']:<32} {u['a']:<9} {u['e']:<8} p={str(u['p']):<5} {u['d']}")

        print("\n== control: restart bt-healthcheck.service ==")
        status_box.clear()
        await client.write_gatt_char(SVC_CTRL, bytes([3]) + b"bt-healthcheck.service")
        print("  result:", await wait_status())

        print("\n== control: stop bt-healthcheck.service ==")
        status_box.clear()
        await client.write_gatt_char(SVC_CTRL, bytes([2]) + b"bt-healthcheck.service")
        print("  result:", await wait_status())
        status_box.clear()
        await client.write_gatt_char(SVC_CTRL, bytes([1]) + b"bt-healthcheck.service")
        print("  start:", await wait_status())

        print("\n== control: refuse self-restart ==")
        status_box.clear()
        await client.write_gatt_char(SVC_CTRL, bytes([3]) + b"btprovd.service")
        print("  result:", await wait_status())

        print("\n== control: refuse path traversal ==")
        status_box.clear()
        await client.write_gatt_char(SVC_CTRL, bytes([1]) + b"../../etc/passwd")
        print("  result:", await wait_status())


if __name__ == "__main__":
    for attempt in range(1, 4):
        print(f"===== attempt {attempt} =====")
        try:
            asyncio.run(main())
            break
        except Exception as exc:  # noqa: BLE001
            print(f"  [retry] {type(exc).__name__}: {exc}")
            time.sleep(3)
