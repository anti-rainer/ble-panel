"""One-shot BLE end-to-end check for the btprovd backend (bleak 3.x API).

Usage: python check_ble.py [passphrase]
Connects by address (no scan), enumerates services, authenticates, reads
Wi-Fi status, scans networks, lists saved ones, and echoes a marker through
the BLE terminal.
"""

import asyncio
import os
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("BT_ADDR", "02:00:05:A2:10:39")
PASS = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("BT_PASS", "410yyds")

AUTH = "c0de2001-0000-1000-8000-00805f9b34fb"
SSID = "c0de2002-0000-1000-8000-00805f9b34fb"
PSK = "c0de2003-0000-1000-8000-00805f9b34fb"
SCAN = "c0de2004-0000-1000-8000-00805f9b34fb"
SCAN_RES = "c0de2005-0000-1000-8000-00805f9b34fb"
STATUS = "c0de2007-0000-1000-8000-00805f9b34fb"
WIFI_STATUS = "c0de2009-0000-1000-8000-00805f9b34fb"
KNOWN = "c0de200a-0000-1000-8000-00805f9b34fb"
TERM_IN = "c0de200c-0000-1000-8000-00805f9b34fb"
TERM_OUT = "c0de200d-0000-1000-8000-00805f9b34fb"
TERM_CTRL = "c0de200e-0000-1000-8000-00805f9b34fb"
HOT_CONFIG = "c0de2014-0000-1000-8000-00805f9b34fb"

failures = []


def check(label, ok, extra=""):
    print(f"  [{'PASS' if ok else 'FAIL'}] {label} {extra}")
    if not ok:
        failures.append(label)


def wifi_status(raw: bytes):
    i = 0
    connected = raw[i] == 1
    i += 1
    slen = raw[i]
    i += 1
    ssid = raw[i : i + slen].decode("utf-8", "replace")
    i += slen
    ilen = raw[i]
    i += 1
    ip = raw[i : i + ilen].decode()
    i += ilen
    hotspot = i < len(raw) and raw[i] == 1
    return connected, ssid, ip, hotspot


async def wait(evt, seconds, label):
    try:
        await asyncio.wait_for(evt.wait(), seconds)
        return True
    except asyncio.TimeoutError:
        return False


async def main():
    async with BleakClient(ADDR, timeout=30.0) as client:
        check("connect", client.is_connected, f"mtu={client.mtu_size}")

        uuids = {c.uuid.lower() for s in client.services for c in s.characteristics}
        check("service has 20 characteristics", len([u for u in uuids if u.startswith("c0de20")]) == 20,
              f"found {len([u for u in uuids if u.startswith('c0de20')])}")

        raw = await client.read_gatt_char(WIFI_STATUS)
        connected, ssid, ip, hotspot = wifi_status(bytes(raw))
        check("wifi-status read", True, f"connected={connected} ssid={ssid!r} ip={ip} hotspot={hotspot}")

        hc = await client.read_gatt_char(HOT_CONFIG)
        check("hotspot-config read", len(hc) >= 3, f"{bytes(hc).hex()}")

        # --- auth ---
        status_evt = asyncio.Event()
        codes = []

        def on_status(_c, data):
            codes.append(data[0])
            # code 0 is the cached initial status pushed on StartNotify; the
            # auth result is what we are waiting for.
            if data[0] != 0:
                status_evt.set()

        await client.start_notify(STATUS, on_status)
        # Wait for the initial cached push so it can't be mistaken for a result.
        await asyncio.sleep(0.8)
        status_evt.clear()
        codes.clear()
        await client.write_gatt_char(AUTH, PASS.encode(), response=True)
        got = await wait(status_evt, 8, "auth")
        check("auth", got and codes and codes[-1] == 1, f"codes={codes}")

        # --- scan ---
        scan_items = []
        scan_done = asyncio.Event()

        def on_scan(_c, data):
            if data[0] & 1:
                scan_done.set()
                return
            scan_items.append(bytes(data[4 : 4 + data[3]]).decode("utf-8", "replace"))

        await client.start_notify(SCAN_RES, on_scan)
        await client.write_gatt_char(SCAN, b"\x01", response=True)
        got = await wait(scan_done, 45, "scan")
        check("wifi scan", got and len(scan_items) > 0, f"{len(scan_items)} nets: {scan_items[:5]}")

        # --- known networks ---
        known = []
        known_done = asyncio.Event()
        wrote_ssid = False

        def on_known(_c, data):
            if data[0] & 1:
                known_done.set()
                return
            known.append(bytes(data[4 : 4 + data[3]]).decode("utf-8", "replace"))

        await client.start_notify(KNOWN, on_known)
        await asyncio.sleep(0.5)
        got = await wait(known_done, 8, "known")
        check("known networks stream", got, f"{known}")

        # --- terminal ---
        term = bytearray()
        term_hit = asyncio.Event()

        def on_term(_c, data):
            term.extend(bytes(data))
            if b"BLE-TERM-OK" in term:
                term_hit.set()

        await client.start_notify(TERM_OUT, on_term)
        await asyncio.sleep(0.5)
        await client.write_gatt_char(TERM_CTRL, bytes([1, 24, 80]), response=True)
        await client.write_gatt_char(TERM_IN, b"echo BLE-TERM-OK\n", response=True)
        got = await wait(term_hit, 12, "term")
        check("ble terminal echo", got, f"{len(term)} bytes")

        # --- empty PSK write (saved-network path) ---
        await client.write_gatt_char(PSK, b"", response=True)
        await client.write_gatt_char(SSID, b"", response=True)
        check("empty ssid/psk writes", True)

    print()
    if failures:
        print("FAILED:", ", ".join(failures))
        return 1
    print("ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    # Windows' WinRT BLE stack intermittently cancels a GATT operation right
    # after connect (ERROR_CANCELLED / 0x800704C7) when it re-enumerates a
    # cached device. That is a central-side flake, not a device fault, so the
    # whole run is retried a few times.
    attempts = 3
    rc = 1
    for attempt in range(1, attempts + 1):
        failures.clear()
        print(f"===== attempt {attempt}/{attempts} =====")
        try:
            rc = asyncio.run(main())
        except Exception as exc:  # noqa: BLE001 - surface the WinRT error text
            print(f"  [FAIL] exception: {type(exc).__name__}: {exc}")
            rc = 1
        if rc == 0:
            break
        time.sleep(3)
    sys.exit(rc)
