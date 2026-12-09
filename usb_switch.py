"""Switch the USB mode once over BLE and wait for the result.

Usage: python usb_switch.py <1..5> [passphrase]
  1 rndis / 2 ncm / 3 both / 4 host / 5 device
"""

import asyncio
import json
import os
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("BT_ADDR", "02:00:05:A2:10:39")
MODE = int(sys.argv[1]) if len(sys.argv) > 1 else 3
PASS = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("BT_PASS", "410yyds")

AUTH = "c0de2001-0000-1000-8000-00805f9b34fb"
STATUS = "c0de2007-0000-1000-8000-00805f9b34fb"
USB = "c0de2018-0000-1000-8000-00805f9b34fb"
CTRL = "c0de2019-0000-1000-8000-00805f9b34fb"

NAMES = {1: "rndis", 2: "ncm", 3: "both", 4: "host", 5: "device"}
status = []


def on_status(_c, d):
    if d[0] != 0:
        status.append((d[0], bytes(d[2:]).decode("utf-8", "replace")))
        print(f"  [status] {d[0]} {status[-1][1]!r}")


class Collector:
    def __init__(self):
        self.buf = bytearray()
        self.done = asyncio.Event()

    def feed(self, _c, data):
        if self.done.is_set():
            return
        b = bytes(data)
        self.buf.extend(b[1:])
        if b[0] & 1:
            self.done.set()


async def read_usb(client, timeout=20):
    col = Collector()
    waiter = asyncio.ensure_future(col.done.wait())
    await client.start_notify(USB, col.feed)
    try:
        await asyncio.wait_for(waiter, timeout)
    finally:
        await client.stop_notify(USB)
    return json.loads(bytes(col.buf).decode("utf-8"))


async def main():
    async with BleakClient(ADDR, timeout=35.0) as client:
        await client.start_notify(STATUS, on_status)
        await asyncio.sleep(0.8)
        status.clear()
        await client.write_gatt_char(AUTH, PASS.encode(), response=True)
        for _ in range(30):
            if any(c == 1 for c, _ in status):
                break
            await asyncio.sleep(0.2)

        print(f"switching to {NAMES[MODE]}...")
        status.clear()
        await client.write_gatt_char(CTRL, bytes([MODE]))

        # wait for a terminal status (12 ok / 15 failed) up to 90 s
        for _ in range(360):
            if any(c in (14, 15) for c, _ in status):
                break
            await asyncio.sleep(0.25)

        await asyncio.sleep(2)
        st = await read_usb(client)
        nets = ", ".join(f"{n['n']}={'up' if n['up'] else 'down'}" for n in st["nets"])
        print(f"RESULT mode={st['mode']} saved={st.get('saved')} role={st['role']} "
              f"udc={st['udc'] or '-'} state={st['state'] or '-'} nets=[{nets}]")


if __name__ == "__main__":
    for attempt in range(1, 4):
        try:
            asyncio.run(main())
            break
        except Exception as exc:  # noqa: BLE001
            print(f"  [retry] {type(exc).__name__}: {exc}")
            time.sleep(3)
