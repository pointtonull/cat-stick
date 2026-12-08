#!/usr/bin/env python3
"""Log when the stick advertises: one line per window it is heard, with its length and the time since
the last window began (ADR-011's sync wake: about 10 s every interval while a message is queued).

    ~/.local/share/voicestick/venv/bin/python host/adv_watch.py [--name VS-61E0] [--minutes 30] [--log FILE]

macOS reports a device once per scan (bleak passes no AllowDuplicates option), so the script runs
back-to-back short scans and notes in each whether the stick was heard. A window starts at the first
scan that hears it and is reported gone once `--gap` s (20) pass unheard; its length runs to the last scan that
heard it, good to about one scan at each edge.
"""

import argparse
import asyncio
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

SCAN_S = 1.5


@dataclass
class Tracker:
    """Turns (time, heard) samples into window open/close events. A scan often misses a stick that
    is advertising (for up to 15 s on 2026-12-07), so a window ends only after `gap` s unheard."""
    gap: float = 20.0
    window_start: float | None = None
    last_seen: float | None = None
    starts: list[float] = field(default_factory=list)

    def update(self, t: float, heard: bool) -> str | None:
        if heard:
            self.last_seen = t
            if self.window_start is None:
                self.window_start = t
                since = f", {t - self.starts[-1]:.0f} s after the last window began" if self.starts else ""
                self.starts.append(t)
                return f"heard{since}"
            return None
        if self.window_start is not None and self.last_seen is not None and t - self.last_seen > self.gap:
            length = self.last_seen - self.window_start
            self.window_start = None
            return f"gone, heard for {length:.1f} s (+/- {SCAN_S} s)"
        return None


async def heard(name: str) -> bool:
    from bleak import BleakScanner  # the vs client's venv; the Tracker test needs no bleak

    found = await BleakScanner.discover(timeout=SCAN_S, return_adv=True)
    return any((adv.local_name or dev.name or "") == name for dev, adv in found.values())


async def watch(name: str, minutes: float, log: Path | None, gap: float) -> None:
    tracker = Tracker(gap=gap)
    end = time.monotonic() + minutes * 60
    out = log.open("a", buffering=1) if log else None
    while time.monotonic() < end:
        is_heard = await heard(name)
        event = tracker.update(time.monotonic(), is_heard)
        if event:
            line = f"{time.strftime('%H:%M:%S')} {name} {event}"
            print(line, flush=True)
            if out:
                out.write(line + "\n")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n\n")[0])
    parser.add_argument("--name", default="VS-61E0")
    parser.add_argument("--minutes", type=float, default=30.0)
    parser.add_argument("--log", type=Path)
    parser.add_argument("--gap", type=float, default=20.0, help="seconds unheard that end a window (default 20)")
    args = parser.parse_args(argv)
    asyncio.run(watch(args.name, args.minutes, args.log, args.gap))
    return 0


if __name__ == "__main__":
    sys.exit(main())
