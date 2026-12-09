"""Exercise the USB gadget mode characteristic over BLE.

Usage: python usb_probe.py [passphrase] [--switch]

Without --switch it only reads the status (safe). With --switch it walks
rndis -> ncm -> both -> host -> device, reading status after each step. The
host step kills the USB network link, so afterwards *only* BLE can bring it
back — which is exactly what this probe demonstrates.
"""

import asyncio
import json
import os
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("BT_ADDR", "02:00:05:A2:10:39")
ARGS = [a for a in sys.argv[1:] if not a.startswith("--")]
PASS = ARGS[0] if ARGS else os.environ.get("BT_PASS", "410yyds")
DO_SWITCH = "--switch" in sys.argv

AUTH = "c0de2001-0000-1000-8000-00805f9b34fb"
STATUS = "c0de2007-0000-1000-8000-00805f9b34fb"
USB = "c0de2018-0000-1000-8000-00805f9b34fb"
USB_CTRL = "c0de2019-0000-1000-8000-00805f9b34fb"

MODES = {1: "rndis", 2: "ncm", 3: "both", 4: "host", 5: "device"}

status_box = []


def on_status(_c, data):
    if data[0] != 0:
        status_box.append((data[0], bytes(data[2:]).decode("utf-8", "replace")))


class Collector:
    def __init__(self):
        self.buf = bytearray()
        self.done = asyncio.Event()

    def feed(self, _c, data):
        if self.done.is_set():
            return  # ignore anything after the terminal frame
        b = bytes(data)
        self.buf.extend(b[1:])
        if b[0] & 1:
            self.done.set()


async def read_usb(client):
    col = Collector()
    waiter = asyncio.ensure_future(col.done.wait())
    await client.start_notify(USB, col.feed)
    try:
        await asyncio.wait_for(waiter, 15)
    finally:
        await client.stop_notify(USB)
    return json.loads(bytes(col.buf).decode("utf-8"))


async def wait_status(timeout=25.0):
    for _ in range(int(timeout * 4)):
        if status_box:
            return status_box[-1]
        await asyncio.sleep(0.25)
    return None


def show(st):
    nets = ", ".join(f"{n['n']}={n['ip']}({'up' if n['up'] else 'down'})" for n in st.get("nets", []))
    print(f"  mode={st['mode']:<6} role={st['role']:<7} udc={st['udc'] or '-'} "
          f"state={st['state'] or '-'} speed={st['speed'] or '-'}")
    print(f"  functions={st['functions']}  nets=[{nets}]")
    print(f"  caps={st['caps']}")


async def switch(client, code):
    status_box.clear()
    await client.write_gatt_char(USB_CTRL, bytes([code]))
    res = await wait_status(45)
    print(f"  switch -> {MODES.get(code)} => {res}")
    await asyncio.sleep(2.5)


async def main():
    async with BleakClient(ADDR, timeout=35.0) as client:
        print(f"connected mtu={client.mtu_size}")
        await client.start_notify(STATUS, on_status)
        status_box.clear()
        await client.write_gatt_char(AUTH, PASS.encode(), response=True)
        print("auth:", await wait_status())

        print("\n== usb status ==")
        st = await read_usb(client)
        show(st)

        if not DO_SWITCH:
            print("\n(read-only; pass --switch to walk the modes)")
            return

        for code in (1, 2, 3, 4, 5):
            print(f"\n== switch to {MODES[code]} ==")
            await switch(client, code)
            st = await read_usb(client)
            show(st)


if __name__ == "__main__":
    for attempt in range(1, 4):
        print(f"===== attempt {attempt} =====")
        try:
            asyncio.run(main())
            break
        except Exception as exc:  # noqa: BLE001
            print(f"  [retry] {type(exc).__name__}: {exc}")
            time.sleep(3)
