#!/usr/bin/env python3
"""Exercise the stick's store.* RPCs (ADR-006) over BLE: list, pull, and the refusal checks.

    VS=~/.local/share/voicestick/venv/bin/python
    $VS host/store_sync.py list                     every stored message, page by page
    $VS host/store_sync.py pull [--id N ...]        read each to OUT/NNNNNNNN.vsm, check it, keep it
    $VS host/store_sync.py pull --delete ...        ... then store.delete each one saved and checked
    $VS host/store_sync.py check [--id N]           refusals, resume, stop, replace; deletes nothing

It runs with the `vs` client's venv (bleak and the `voicestick` package; the client is not published yet) and
reuses its Session and BleTransport; the 0x05 store_data frames reach it through the session's
`record` hook, so the client needs no change. A message is deleted only after its bytes are written
and fsynced under OUT and their length and SHA-256, read back from the disk, are the ones sent to
store.delete. `host/store_dump.py list OUT` and `capture OUT DIR` work on what `pull` saves.
Protocol: docs/protocol.md, "store.list / store.read / store.delete".
"""

import argparse
import asyncio
import hashlib
import os
import struct
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

T_STORE_DATA = 0x05
FLAG_START = 0x01
FLAG_END = 0x02
STORE_HEADER = struct.Struct("<BBHHBBIIHH")  # 20 bytes
DEFAULT_OUT = Path.home() / "backups" / "sticks3"
IDLE_TIMEOUT_S = 5.0
DELETE_TIMEOUT_S = 20.0  # the stick hashes the whole file again before it deletes
RESUMES = 3
MIN_LIVE_READ_S = 1.5  # `check`'s busy/replace/stop step needs a read that lasts several RPC round trips


@dataclass
class StoreFrame:
    stream_id: int
    flags: int
    message_id: int
    offset: int
    payload: bytes


def parse_store_frame(data):
    """A 0x05 frame, or None for any other stream frame. ValueError when it is cut short."""
    if len(data) < 2 or data[0] != 2 or data[1] != T_STORE_DATA:
        return None
    if len(data) < STORE_HEADER.size:
        raise ValueError(f"store_data frame of {len(data)} bytes is shorter than its header")
    _, _, header_len, sid, flags, _, mid, offset, length, _ = STORE_HEADER.unpack_from(data)
    if header_len < STORE_HEADER.size or len(data) < header_len + length:
        raise ValueError("store_data payload is truncated")
    return StoreFrame(sid, flags, mid, offset, bytes(data[header_len:header_len + length]))


@dataclass
class Receiver:
    """Puts one store.read's frames in place; stops at the first frame that is not the next one."""
    message_id: int
    size: int
    data: bytearray = field(default_factory=bytearray)
    frames: int = 0
    done: bool = False
    broken: str | None = None

    @property
    def offset(self):
        return len(self.data)

    def feed(self, frame):
        if self.done or self.broken:
            return
        if frame.message_id != self.message_id:
            self.broken = f"frame for message {frame.message_id}"
        elif frame.offset != self.offset:
            self.broken = f"gap: expected offset {self.offset}, got {frame.offset}"
        elif self.offset + len(frame.payload) > self.size:
            self.broken = f"frame runs past the {self.size}-byte file"
        else:
            self.data += frame.payload
            self.frames += 1
            end = bool(frame.flags & FLAG_END)
            if end != (self.offset == self.size):
                self.broken = f"end flag {end} at offset {self.offset} of {self.size}"
            self.done = end and not self.broken


def save_durably(path, data):
    """Writes `data` to `path` through a temp name, fsyncs the file and its folder."""
    path.parent.mkdir(parents=True, exist_ok=True)
    part = path.with_suffix(path.suffix + ".part")
    with open(part, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(part, path)
    fd = os.open(path.parent, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def digest_on_disk(path):
    data = path.read_bytes()
    return len(data), hashlib.sha256(data).hexdigest()


def say(text):
    print(text, flush=True)


class Link:
    """A connected Session, the stream frames of store reads, and the device events."""

    def __init__(self, session, transport):
        self.session = session
        self.transport = transport
        self.frames = asyncio.Queue()
        self.closed = {}  # stream_id -> stream.closed reason, every one seen

    def record(self, kind, data):
        if kind != "stream":
            return
        try:
            frame = parse_store_frame(data)
        except ValueError as exc:
            say(f"  ! {exc}")
            return
        if frame is not None:
            self.frames.put_nowait(frame)

    def closed_events(self):
        """stream.closed events seen so far, {stream_id: reason}; other events are dropped."""
        while not self.session.events.empty():
            ev = self.session.events.get_nowait()
            if getattr(ev, "name", None) == "stream.closed":
                self.closed[int(ev.data.get("stream_id", -1))] = ev.data.get("reason")
        return self.closed

    def drain(self):
        while not self.frames.empty():
            self.frames.get_nowait()

    async def list_all(self):
        out, after = [], 0
        while True:
            page = await self.session.call("store.list", {"after_id": after})
            out += page["messages"]
            if not page["more"] or not page["messages"]:
                return out, page
            after = page["messages"][-1]["id"]

    async def read(self, mid, size, offset=0, data=b""):
        """The whole message, resuming from what it holds after a gap or a closed stream."""
        rx = Receiver(mid, size, bytearray(data[:offset]))
        started = time.monotonic()
        for attempt in range(RESUMES + 1):
            res = await self.session.call("store.read", {"id": mid, "offset": rx.offset})
            sid = res["stream_id"]
            if res["bytes"] != size:
                raise RuntimeError(f"store.read says {res['bytes']} bytes, store.list said {size}")
            while not rx.done and not rx.broken:
                closed = self.closed_events()
                if sid in closed:
                    rx.broken = f"stream.closed {closed[sid]}"
                    break
                try:
                    frame = await asyncio.wait_for(self.frames.get(), IDLE_TIMEOUT_S)
                except asyncio.TimeoutError:
                    rx.broken = f"no frame for {IDLE_TIMEOUT_S:.0f} s"
                    break
                if frame.stream_id == sid:
                    rx.feed(frame)
            if rx.done:
                secs = time.monotonic() - started
                say(f"  read {mid}: {size} bytes in {rx.frames} frames, {secs:.2f} s, "
                    f"{size / max(secs, 1e-6) / 1024:.1f} KiB/s, {attempt} resumes")
                return bytes(rx.data)
            say(f"  read {mid} stopped at {rx.offset}/{size}: {rx.broken}; resuming")
            if attempt < RESUMES:
                try:
                    await self.session.call("stream.stop", {"stream_id": sid})
                except Exception as exc:  # the stick already ended it
                    say(f"  stream.stop {sid}: {exc}")
                self.drain()
                rx.broken = None
        raise RuntimeError(f"message {mid}: gave up at {rx.offset} of {size} bytes")


async def connect(args):
    from voicestick.session import Session
    from voicestick.transport import BleTransport, find_stick

    say(f"waiting up to {args.wait:.0f} s for {args.name or 'a Voice Stick'} (press the front button if it sleeps)")
    device = await find_stick(args.name, args.wait)
    if device is None:
        raise SystemExit("not found")
    transport = BleTransport(device)
    link = Link(None, transport)
    link.session = Session(transport, record=link.record)
    await transport.connect(link.session.on_control, link.session.on_stream)
    info = await link.session.open()
    store = info.get("store")
    say(f"{device.name}: firmware {info.get('firmware_version')}, mtu {transport.mtu}, store {store}")
    if store is None:
        raise SystemExit("device.get_info has no `store`: this firmware has no store.* methods")
    return link


def describe(m):
    if m.get("damaged"):
        return f"{m['id']:>8}  {m['bytes']:>8} B  damaged"
    return (f"{m['id']:>8}  {m['bytes']:>8} B  {m['frames']:>6} frames  {m['frames'] * 0.06:7.1f} s  "
            f"flags={m['flags']} gesture={m['gesture']} started_ms={m['started_ms']}")


async def cmd_list(link, _args):
    messages, last = await link.list_all()
    for m in messages:
        say(describe(m))
    say(f"{len(messages)} messages, total {last['total']}, used {last['used']} of {last['capacity']}, full={last['full']}")
    return 0


async def cmd_pull(link, args):
    from store_dump import describe as describe_file, parse_message

    out = Path(args.out).expanduser() / time.strftime("sync-%Y%m%d-%H%M%S")
    messages, _ = await link.list_all()
    if args.id:
        messages = [m for m in messages if m["id"] in set(args.id)]
    failed = 0
    for m in messages:
        mid, size = m["id"], m["bytes"]
        data = await link.read(mid, size)
        path = out / f"{mid:08d}.vsm"
        save_durably(path, data)
        on_disk, sha = digest_on_disk(path)
        if on_disk != size:
            say(f"  {path}: {on_disk} bytes on disk, the stick has {size}: kept on the stick")
            failed += 1
            continue
        try:
            say(f"  {describe_file(parse_message(path.name, data))}")
        except ValueError as exc:
            say(f"  {exc}")
        if not args.delete:
            continue
        try:
            res = await link.session.call("store.delete", {"id": mid, "bytes": size, "sha256": sha},
                                          timeout=DELETE_TIMEOUT_S)
            say(f"  deleted {mid} from the stick: {res}")
        except Exception as exc:
            say(f"  delete {mid} refused: {exc}")
            failed += 1
    say(f"{len(messages)} messages saved in {out}" if messages else "nothing to pull")
    return 1 if failed else 0


async def expect_error(link, code, method, params, timeout=None):
    from voicestick.session import RpcError

    try:
        res = await link.session.call(method, params, **({"timeout": timeout} if timeout else {}))
    except RpcError as exc:
        ok = exc.code == code
        say(f"  {'ok ' if ok else 'BAD'} {method} {params} -> {exc.code}: {exc.message}")
        return ok
    say(f"  BAD {method} {params} -> {res}, expected {code}")
    return False


async def cmd_check(link, args):
    results = []
    messages, last = await link.list_all()
    say(f"list: {len(messages)} messages, total {last['total']}")
    results.append(len(messages) == last["total"])

    say("refusals")
    zero = "0" * 64
    unknown = 99999999
    results += [
        await expect_error(link, "invalid_params", "store.list", {"after_id": -1}),
        await expect_error(link, "invalid_params", "store.read", {}),
        await expect_error(link, "invalid_params", "store.read", {"id": 0}),
        await expect_error(link, "invalid_params", "store.delete", {"id": 1, "bytes": 1}),
        await expect_error(link, "invalid_params", "store.delete", {"id": 1, "bytes": 1, "sha256": "xyz"}),
        await expect_error(link, "not_found", "store.read", {"id": unknown}),
        await expect_error(link, "not_found", "store.delete", {"id": unknown, "bytes": 1, "sha256": zero}),
    ]
    pick = [m for m in messages if not args.id or m["id"] == args.id]
    if not pick:
        say("no stored message to read: record one on the stick and run again")
        return 1
    m = max(pick, key=lambda x: x["bytes"]) if not args.id else pick[0]
    mid, size = m["id"], m["bytes"]
    say(f"message {mid}, {size} bytes")

    started = time.monotonic()
    data = await link.read(mid, size)
    read_s = time.monotonic() - started
    sha = hashlib.sha256(data).hexdigest()
    results += [
        await expect_error(link, "mismatch", "store.delete", {"id": mid, "bytes": size + 1, "sha256": sha},
                           DELETE_TIMEOUT_S),
        await expect_error(link, "mismatch", "store.delete", {"id": mid, "bytes": size - 1, "sha256": sha},
                           DELETE_TIMEOUT_S),
        await expect_error(link, "mismatch", "store.delete", {"id": mid, "bytes": size, "sha256": zero},
                           DELETE_TIMEOUT_S),
        await expect_error(link, "invalid_params", "store.read", {"id": mid, "offset": size + 1}),
    ]
    again = {x["id"]: x["bytes"] for x in (await link.list_all())[0]}
    kept = again.get(mid) == size
    say(f"  {'ok ' if kept else 'BAD'} message {mid} still stored after the refused deletes")
    results.append(kept)

    say("resume from the middle")
    half = size // 2
    tail = await link.read(mid, size, offset=half, data=data)
    same = tail == data
    say(f"  {'ok ' if same else 'BAD'} bytes {half}.. match the full read")
    results.append(same)

    if read_s < MIN_LIVE_READ_S:
        say(f"delete while reading, stop, replace: skipped, the full read took {read_s:.2f} s and the step "
            f"needs {MIN_LIVE_READ_S} s or more; record a longer message for this step")
        bad = results.count(False)
        say(f"check: {len(results) - bad} of {len(results)} ok, one step skipped; nothing was deleted")
        return 1 if bad else 0
    say("delete while reading, stop, replace")
    link.drain()
    first = (await link.session.call("store.read", {"id": mid}))["stream_id"]
    results.append(await expect_error(link, "busy", "store.delete", {"id": mid, "bytes": size, "sha256": zero}))
    second = (await link.session.call("store.read", {"id": mid}))["stream_id"]
    await asyncio.sleep(0.3)
    replaced = link.closed_events().get(first) == "replaced"
    say(f"  {'ok ' if replaced else 'BAD'} the first read closed with `replaced`")
    results.append(replaced)
    try:
        await link.session.call("stream.stop", {"stream_id": second})
    except Exception as exc:
        say(f"  BAD stream.stop {second}: {exc} (the read ended before the stop)")
        results.append(False)
    await asyncio.sleep(0.5)
    link.drain()
    await asyncio.sleep(1.0)
    late = 0
    while not link.frames.empty():
        late += link.frames.get_nowait().stream_id == second
    say(f"  {'ok ' if late == 0 else 'BAD'} {late} frames of the stopped read after 1.5 s")
    results.append(late == 0)

    bad = results.count(False)
    say(f"check: {len(results) - bad} of {len(results)} ok; nothing was deleted")
    return 1 if bad else 0


async def run(args):
    sys.path.insert(0, str(Path(__file__).resolve().parent))  # store_dump
    link = await connect(args)
    try:
        return await {"list": cmd_list, "pull": cmd_pull, "check": cmd_check}[args.cmd](link, args)
    finally:
        await link.transport.close()


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--name", help="VS-XXXX (default: the first Voice Stick heard)")
    p.add_argument("--wait", type=float, default=60, help="seconds to wait for the stick")
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list")
    pull = sub.add_parser("pull")
    pull.add_argument("--id", type=int, action="append", help="only this message (repeatable)")
    pull.add_argument("--out", default=str(DEFAULT_OUT), help="a sync-<time> folder is made inside it")
    pull.add_argument("--delete", action="store_true", help="store.delete each message once saved and checked")
    check = sub.add_parser("check")
    check.add_argument("--id", type=int, help="message to test with (default: the largest)")
    args = p.parse_args(argv)
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
