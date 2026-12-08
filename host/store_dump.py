#!/usr/bin/env python3
"""Read the stick's message store (ADR-005) from a dump of its `storage` partition.

    host/stick.py dump-store                      save the partition to ~/backups/sticks3/ (download mode)
    host/store_dump.py list DUMP                  one line per message: id, flags, frames, length, sequence gaps
    host/store_dump.py capture DUMP OUTDIR        each message as a capture JSONL that `vs decode` replays

DUMP is the raw partition (LittleFS, 4 KB blocks; extracted with littlefs-python through uvx) or a
directory of already extracted `.vsm`/`.tmp` files. A capture holds the message's Opus frames as
protocol-v2 audio frames between a start and an end marker, timed 60 ms apart from the message's
start, so `vs decode OUTDIR/00000001.jsonl --wav-dir W` (the `vs` client, not published yet) writes the
WAV and `vs transcribe` runs Whisper on it. File format: firmware/components/store/include/store_core.h.
"""

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

BLOCK_SIZE = 4096
MAGIC = b"VSM1"
HEADER = struct.Struct("<4sBBHIHBBIHHII")  # 32 bytes
RECORD = struct.Struct("<HH")  # payload length, low 16 bits of seq
TRAILER = struct.Struct("<HHHBBI")  # 0, body length 8, flags, gesture, 0, frames
MAX_PAYLOAD = 1275
FLAGS = {0x1: "recovered", 0x2: "full", 0x4: "write_error"}
AUDIO = struct.Struct("<BBHHBBIIH")  # protocol v2 audio frame header, 18 bytes
FLAG_START, FLAG_END = 0x01, 0x02
EXTRACT = ["uvx", "--quiet", "--from", "littlefs-python", "littlefs-python", "extract"]


@dataclass
class Message:
    name: str
    id: int
    stream_id: int
    codec: int
    channels: int
    sample_rate: int
    frame_ms: int
    started_ms: int
    seqs: list = field(default_factory=list)  # 16-bit, as stored
    payloads: list = field(default_factory=list)
    trailer: tuple | None = None  # (flags, gesture, frames)
    tail: int = 0  # bytes after the last whole record that are not a trailer

    @property
    def flags(self):
        return self.trailer[0] if self.trailer else None

    def flag_names(self):
        if self.trailer is None:
            return "no-trailer"
        names = [name for bit, name in FLAGS.items() if self.trailer[0] & bit]
        return ",".join(names) or "-"

    def gaps(self):
        """Sequence numbers missing between stored frames (16-bit arithmetic)."""
        return sum(((b - a) & 0xFFFF) - 1 for a, b in zip(self.seqs, self.seqs[1:]))

    def seq32(self):
        """The stored seqs unwrapped into a monotonic 32-bit run, starting at the first one."""
        out = []
        for s in self.seqs:
            out.append(s if not out else out[-1] + ((s - out[-1]) & 0xFFFF))
        return out


def parse_message(name, data):
    """Parse one message file. Raises ValueError for a missing or foreign header."""
    if len(data) < HEADER.size:
        raise ValueError(f"{name}: {len(data)} bytes, shorter than the {HEADER.size}-byte header")
    magic, version, header_len, _, mid, stream_id, codec, channels, rate, frame_ms, _, started, _ = (
        HEADER.unpack_from(data))
    if magic != MAGIC or version != 1 or header_len != HEADER.size:
        raise ValueError(f"{name}: not a VSM1 v1 message (magic {magic!r}, version {version}, header {header_len})")
    msg = Message(name, mid, stream_id, codec, channels, rate, frame_ms, started)
    pos = HEADER.size
    while len(data) - pos >= RECORD.size:
        length, seq = RECORD.unpack_from(data, pos)
        if length == 0:
            if len(data) - pos == TRAILER.size:
                _, body, flags, gesture, _, frames = TRAILER.unpack_from(data, pos)
                if body == TRAILER.size - RECORD.size:
                    msg.trailer = (flags, gesture, frames)
                    pos = len(data)
            break
        if length > MAX_PAYLOAD or pos + RECORD.size + length > len(data):
            break
        msg.seqs.append(seq)
        msg.payloads.append(bytes(data[pos + RECORD.size:pos + RECORD.size + length]))
        pos += RECORD.size + length
    msg.tail = len(data) - pos
    return msg


def audio_frame(stream_id, flags, seq, ts, payload=b""):
    return AUDIO.pack(2, 1, AUDIO.size, stream_id, flags, 0, seq & 0xFFFFFFFF, ts & 0xFFFFFFFF,
                      len(payload)) + payload


def capture_lines(msg):
    """The message as `vs` capture records: start marker, one frame per packet, end marker."""
    seqs = msg.seq32()
    first = seqs[0] if seqs else 0
    frames = [audio_frame(msg.stream_id, FLAG_START, first - 1, msg.started_ms)]
    for i, (seq, payload) in enumerate(zip(seqs, msg.payloads)):
        frames.append(audio_frame(msg.stream_id, 0, seq, msg.started_ms + i * msg.frame_ms, payload))
    end_seq = (seqs[-1] if seqs else first) + 1
    frames.append(audio_frame(msg.stream_id, FLAG_END, end_seq, msg.started_ms + len(seqs) * msg.frame_ms))
    return [json.dumps({"t": round(i * msg.frame_ms / 1000, 3), "ch": "stream", "hex": f.hex()})
            for i, f in enumerate(frames)]


def message_files(folder):
    return sorted(p for p in Path(folder).rglob("*") if p.suffix in (".vsm", ".tmp") and p.is_file())


def read_dump(dump, work):
    """The message files of DUMP (a partition image or a folder), extracting an image into WORK."""
    dump = Path(dump)
    if dump.is_dir():
        return message_files(dump)
    subprocess.run([*EXTRACT, "--block-size", str(BLOCK_SIZE), str(dump), str(work)], check=True)
    return message_files(work)


def describe(msg):
    frames = len(msg.payloads)
    trailer_frames = msg.trailer[2] if msg.trailer else None
    agree = "" if trailer_frames in (None, frames) else f" (trailer says {trailer_frames})"
    return (f"{msg.name}: id={msg.id} stream={msg.stream_id} frames={frames}{agree} "
            f"audio={frames * msg.frame_ms / 1000:.2f}s flags={msg.flag_names()} gaps={msg.gaps()} "
            f"tail={msg.tail} started_ms={msg.started_ms}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n\n")[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list").add_argument("dump")
    p = sub.add_parser("capture")
    p.add_argument("dump")
    p.add_argument("outdir", type=Path)
    args = parser.parse_args(argv)
    with tempfile.TemporaryDirectory() as work:
        files = read_dump(args.dump, work)
        bad = 0
        for path in files:
            try:
                msg = parse_message(path.name, path.read_bytes())
            except ValueError as exc:
                print(exc)
                bad += 1
                continue
            print(describe(msg))
            if args.cmd == "capture" and msg.payloads:
                args.outdir.mkdir(parents=True, exist_ok=True)
                out = args.outdir / f"{msg.id:08d}.jsonl"
                out.write_text("\n".join(capture_lines(msg)) + "\n")
                print(f"  -> {out}")
        others = [p for p in Path(work).rglob("*") if p.is_file() and p.suffix not in (".vsm", ".tmp")]
        print(f"{len(files)} message files, {bad} unreadable, {len(others)} other files")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
