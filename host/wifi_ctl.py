#!/usr/bin/env python3
"""Drive the stick's wifi.* RPCs (ADR-035) over BLE: store networks, join one, read the result.

    VS=~/.local/share/voicestick/venv/bin/python
    $VS host/wifi_ctl.py get                      state, ssid, rssi, ip, the stored names, free internal heap
    $VS host/wifi_ctl.py set networks.json        replace the stored list (up to 4); `[]` clears it
    $VS host/wifi_ctl.py connect [--timeout 30]   join the strongest stored network in range; waits for the answer
    $VS host/wifi_ctl.py disconnect               radio off

`set` reads a JSON list of {"ssid": ..., "password": ...} objects from a file (or `-` for stdin): keep that file
outside this repository, which is public (ADR-014); a password is never a command-line argument, never printed,
and the stick never sends one back. An open network has no password key. The stick only starts the radio on
`connect`, and stops it at deep sleep, so a stick on battery sleeps out of Wi-Fi after about a minute with no host.

It runs with the `vs` client's venv, like `store_sync.py`, and shares its BLE connection code. Protocol:
docs/protocol.md section 12.
"""

import argparse
import asyncio
import json
import sys
import time
from pathlib import Path

import store_sync

MAX_NETWORKS = 4
SSID_MAX = 32  # bytes
PASS_MIN, PASS_MAX = 8, 63  # characters; or empty, an open network
POLL_S = 1.0


def read_networks(text):
    """The parsed `set` file: a list of {"ssid", "password"} as the stick takes them, or a ValueError."""
    try:
        raw = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ValueError(f"not JSON: {exc}") from exc
    if not isinstance(raw, list) or len(raw) > MAX_NETWORKS:
        raise ValueError(f"expected a list of at most {MAX_NETWORKS} networks")
    out, seen = [], set()
    for i, item in enumerate(raw):
        if not isinstance(item, dict) or set(item) - {"ssid", "password"}:
            raise ValueError(f"network {i}: expected an object with ssid and password only")
        ssid, password = item.get("ssid"), item.get("password", "")
        if not isinstance(ssid, str) or not isinstance(password, str):
            raise ValueError(f"network {i}: ssid and password are strings")
        if not 1 <= len(ssid.encode()) <= SSID_MAX:
            raise ValueError(f"network {i}: the name is 1 to {SSID_MAX} bytes")
        if password and not PASS_MIN <= len(password) <= PASS_MAX:
            raise ValueError(f"network {i}: the password is {PASS_MIN} to {PASS_MAX} characters, or none")
        if ssid in seen:
            raise ValueError(f"network {i}: {ssid!r} is listed twice")
        seen.add(ssid)
        out.append({"ssid": ssid, "password": password})
    return out


def describe(res):
    """One status as lines of text; wifi.get never carries a password, so there is none to hide."""
    lines = [f"state: {res['state']}"]
    for key in ("ssid", "rssi", "ip", "reason", "disconnect_reason"):
        if key in res:
            lines.append(f"{key}: {res[key]}")
    lines.append(f"stored: {', '.join(res.get('networks', [])) or 'none'} (room for {res.get('max_networks')})")
    lines.append(f"internal heap: {res.get('internal_free')} free, {res.get('internal_free_before')} before Wi-Fi")
    return lines


def show(res):
    for line in describe(res):
        store_sync.say(line)


async def cmd_get(link, _args):
    show(await link.session.call("wifi.get", {}))
    return 0


async def cmd_set(link, args):
    show(await link.session.call("wifi.set", {"networks": args.networks}))
    return 0


async def cmd_connect(link, args):
    res = await link.session.call("wifi.connect", {})
    deadline = time.monotonic() + args.timeout
    while res["state"] in ("scanning", "connecting") and time.monotonic() < deadline:
        await asyncio.sleep(POLL_S)
        res = await link.session.call("wifi.get", {})
    show(res)
    return 0 if res["state"] == "connected" else 1


async def cmd_disconnect(link, _args):
    show(await link.session.call("wifi.disconnect", {}))
    return 0


async def run(args):
    if args.cmd == "set":  # a bad file fails here, before the stick is waited for
        args.networks = read_networks(sys.stdin.read() if args.file == "-" else Path(args.file).read_text())
    link = await store_sync.connect(args)
    try:
        return await {"get": cmd_get, "set": cmd_set, "connect": cmd_connect, "disconnect": cmd_disconnect}[
            args.cmd](link, args)
    finally:
        await link.transport.close()


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--name", help="VS-XXXX (default: the first Voice Stick heard)")
    p.add_argument("--wait", type=float, default=60, help="seconds to wait for the stick")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("get")
    sub.add_parser("set").add_argument("file", help="JSON list of {ssid, password}; keep it outside the repository")
    sub.add_parser("connect").add_argument("--timeout", type=float, default=30, help="seconds to wait for the result")
    sub.add_parser("disconnect")
    args = p.parse_args(argv)
    try:
        return asyncio.run(run(args))
    except ValueError as exc:  # only read_networks raises it
        raise SystemExit(f"{args.file}: {exc}") from exc


if __name__ == "__main__":
    sys.exit(main())
