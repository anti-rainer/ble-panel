"""Run shell commands on the device over the BLE terminal characteristic.

Usage:
  python ble_shell.py -- "<command>" [passphrase]
  python ble_shell.py --file script.sh [passphrase]

Handy when SSH is not reachable (e.g. the USB network is down).

Note: writes are chunked to 18 bytes because a single GATT write larger than
MTU-3 gets truncated by some hosts, which silently corrupts the command.
"""

import asyncio
import os
import re
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("BT_ADDR", "02:00:05:A2:10:39")
AUTH = "c0de2001-0000-1000-8000-00805f9b34fb"
STATUS = "c0de2007-0000-1000-8000-00805f9b34fb"
TERM_IN = "c0de200c-0000-1000-8000-00805f9b34fb"
TERM_OUT = "c0de200d-0000-1000-8000-00805f9b34fb"
TERM_CTRL = "c0de200e-0000-1000-8000-00805f9b34fb"

MARK = "ZZDONEZZ"
CHUNK = 18
out = bytearray()
status_log = []


def on_term(_c, data):
    out.extend(bytes(data))


def on_status(_c, data):
    if data[0] != 0:
        msg = bytes(data[2:]).decode("utf-8", "replace")
        status_log.append((data[0], msg))
        print(f"  [status] {data[0]} {msg!r}")


def parse_args():
    argv = sys.argv[1:]
    pas = os.environ.get("BT_PASS", "410yyds")
    cmd = None
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--":
            i += 1
            continue
        if a == "--file":
            cmd = open(argv[i + 1], encoding="utf-8").read()
            i += 2
            continue
        if cmd is None:
            cmd = a
        else:
            pas = a
        i += 1
    if cmd is None:
        cmd = "uname -a"
    return cmd, pas


async def send_line(client, text, delay=0.12):
    data = (text + "\n").encode()
    for off in range(0, len(data), CHUNK):
        await client.write_gatt_char(TERM_IN, data[off : off + CHUNK])
        await asyncio.sleep(delay)
    await asyncio.sleep(0.25)


async def main():
    cmd, pas = parse_args()
    async with BleakClient(ADDR, timeout=35.0) as client:
        print(f"connected mtu={client.mtu_size}")
        await client.start_notify(STATUS, on_status)
        await asyncio.sleep(0.8)          # let cached status land
        status_log.clear()

        await client.write_gatt_char(AUTH, pas.encode(), response=True)
        for _ in range(30):
            if any(c in (1, 6, 7) for c, _ in status_log):
                break
            await asyncio.sleep(0.2)
        if not any(c == 1 for c, _ in status_log):
            print("auth failed; aborting")
            return

        await client.start_notify(TERM_OUT, on_term)
        await asyncio.sleep(0.8)
        await client.write_gatt_char(TERM_CTRL, bytes([1, 40, 120]))
        await client.write_gatt_char(TERM_IN, b"\x0c")
        await asyncio.sleep(0.4)

        for line in cmd.split("\n"):
            if line.strip():
                await send_line(client, line)

        await asyncio.sleep(0.6)
        await send_line(client, f"echo {MARK}")

        for _ in range(100):
            if MARK.encode() in out:
                break
            await asyncio.sleep(0.3)

        text = bytes(out).decode("utf-8", "replace")
        text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", text)
        text = text.replace(MARK, "")
        print("---- output ----")
        print(text)
        print("---- end ----")


if __name__ == "__main__":
    for attempt in range(1, 4):
        try:
            asyncio.run(main())
            break
        except Exception as exc:  # noqa: BLE001
            print(f"  [retry] {type(exc).__name__}: {exc}")
            time.sleep(3)
