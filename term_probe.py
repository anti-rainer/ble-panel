"""Terminal session probe mimicking the web UI exactly:
subscribe -> wait -> resize -> Ctrl-L -> run commands, and print everything.

Usage: python term_probe.py [passphrase]
"""

import asyncio
import os
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("BT_ADDR", "02:00:05:A2:10:39")
PASS = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("BT_PASS", "410yyds")

AUTH = "c0de2001-0000-1000-8000-00805f9b34fb"
STATUS = "c0de2007-0000-1000-8000-00805f9b34fb"
TERM_IN = "c0de200c-0000-1000-8000-00805f9b34fb"
TERM_OUT = "c0de200d-0000-1000-8000-00805f9b34fb"
TERM_CTRL = "c0de200e-0000-1000-8000-00805f9b34fb"

chunks = []
max_chunk = 0


def on_term(_c, data):
    global max_chunk
    b = bytes(data)
    chunks.append(b)
    max_chunk = max(max_chunk, len(b))
    print(f"  <- {len(b):3d}B  {b[:70]!r}{'...' if len(b) > 70 else ''}")


async def main():
    async with BleakClient(ADDR, timeout=30.0) as client:
        print(f"connected mtu={client.mtu_size}")

        evt = asyncio.Event()

        def on_status(_c, d):
            if d[0] != 0:
                print(f"  [status] {d[0]} {bytes(d[2:]).decode('utf-8', 'replace')!r}")
                evt.set()

        await client.start_notify(STATUS, on_status)
        await client.write_gatt_char(AUTH, PASS.encode(), response=True)
        await asyncio.wait_for(evt.wait(), 8)
        print("auth ok")

        print("== 1. subscribe term-out (backend spawns bash after 300ms) ==")
        await client.start_notify(TERM_OUT, on_term)
        await asyncio.sleep(1.2)
        print(f"   bytes: {sum(len(c) for c in chunks)}")

        print("== 2. resize 24x80 + Ctrl-L ==")
        await client.write_gatt_char(TERM_CTRL, bytes([1, 24, 80]), response=True)
        await client.write_gatt_char(TERM_IN, b"\x0c", response=True)
        await asyncio.sleep(1.5)
        print(f"   bytes: {sum(len(c) for c in chunks)}")

        print("== 3. uname -a ==")
        await client.write_gatt_char(TERM_IN, b"uname -a\n", response=True)
        await asyncio.sleep(3.0)

        print("== 4. seq 1 40 (multi-line output) ==")
        await client.write_gatt_char(TERM_IN, b"seq 1 40\n", response=True)
        await asyncio.sleep(5.0)

        print("== 5. clear (ANSI) ==")
        await client.write_gatt_char(TERM_IN, b"clear\n", response=True)
        await asyncio.sleep(2.0)

        total = sum(len(c) for c in chunks)
        joined = b"".join(chunks)
        print(f"\nTOTAL {total} bytes / {len(chunks)} notifications / largest {max_chunk}B")
        print("  first prompt seen:", b"root@4G-wifi" in joined)
        print("  uname output:", b"Linux 4G-wifi" in joined)
        print("  seq output complete:", all(f"\r\n{i}\r\n".encode() in joined or f"{i}\r\n".encode() in joined for i in (1, 20, 40)))
        print("  ansi clear used:", b"\x1b[" in joined)


if __name__ == "__main__":
    # WinRT 偶发 ERROR_CANCELLED（0x800704C7），整轮重试即可。
    for attempt in range(1, 4):
        chunks.clear()
        max_chunk = 0
        print(f"===== attempt {attempt} =====")
        try:
            asyncio.run(main())
            break
        except Exception as exc:  # noqa: BLE001
            print(f"  [retry] {type(exc).__name__}: {exc}")
            time.sleep(3)
