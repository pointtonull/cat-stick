#!/usr/bin/env python3
"""Reframe the status cats as round close-ups with their state's sign as a badge.

    host/cat_closeups.py                 rewrite firmware/boards/shared/ui_status/assets/cat_*_argb8888.bin
    host/cat_closeups.py --png DIR       also write each icon as DIR/cat_<state>.png, to look at

The stock icons show the whole cat at 112x112, small on the StickS3's 1.14" screen. This crops each
one to the cat's face, enlarges it about 2x into the same 112x112 frame, clips it to a circle, and
pastes the sign that the crop cuts off (Bluetooth, thought bubble, zzz, "!") back at 1x in the top
right corner. Recording keeps its headphones inside the crop; Ready needs no sign.

The source is always the stock art as committed upstream (the fork's base commit, read with `git show`),
so running this again gives the same bytes. Upstream never published the larger sprite sheet the icons
were cut from, so 112 px is the best source there is. Needs Pillow.
"""

import argparse
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageDraw

SIZE = 112
REPO = Path(__file__).resolve().parent.parent
ASSETS = "firmware/boards/shared/ui_status/assets"
STOCK = "8a76198e562f14295e9d8cddb8f62c6e667c74cd"  # upstream firmware-m5stack_stick_s3-v0.6.4, the base of this fork
STATES = ("pairing", "ready", "listening", "thinking", "resting", "error")

# Square crop of the stock icon, in its pixels: left, top, side.
CROPS = {
    "pairing": (37, 33, 52),
    "ready": (21, 25, 52),
    "listening": (19, 18, 74),
    "thinking": (33, 36, 52),
    "resting": (11, 50, 52),
    "error": (18, 37, 52),
}

# The sign cut out of the stock icon (left, top, right, bottom, mask shape) and where it goes (x, y).
CUES = {
    "pairing": ((18, 9, 47, 38), "ellipse", (82, 0)),
    "thinking": ((10, 1, 52, 35), "ellipse", (70, 0)),
    "resting": ((62, 3, 92, 39), "rect", (82, 0)),
    "error": ((74, 5, 103, 34), "ellipse", (83, 0)),
}


def stock_icon(state: str) -> Image.Image:
    path = f"{ASSETS}/cat_{state}_argb8888.bin"
    raw = subprocess.run(
        ["git", "-C", str(REPO), "show", f"{STOCK}:{path}"], check=True, capture_output=True
    ).stdout
    return Image.frombytes("RGBA", (SIZE, SIZE), raw, "raw", "BGRA")


def ellipse_mask(size: tuple[int, int], inset: int = 0) -> Image.Image:
    """Antialiased ellipse filling `size`, drawn at 4x; `inset` is in those 4x pixels."""
    w, h = size
    big = Image.new("L", (w * 4, h * 4), 0)
    ImageDraw.Draw(big).ellipse((inset, inset, w * 4 - 1 - inset, h * 4 - 1 - inset), fill=255)
    return big.resize((w, h), Image.Resampling.LANCZOS)


def masked(image: Image.Image, mask: Image.Image) -> Image.Image:
    alpha = Image.new("L", image.size, 0)
    alpha.paste(image.getchannel("A"), mask=mask)
    out = image.copy()
    out.putalpha(alpha)
    return out


def closeup(stock: Image.Image, state: str) -> Image.Image:
    left, top, side = CROPS[state]
    face = stock.crop((left, top, left + side, top + side)).resize((SIZE, SIZE), Image.Resampling.LANCZOS)
    icon = masked(face, ellipse_mask((SIZE, SIZE), inset=2))
    if state in CUES:
        box, shape, at = CUES[state]
        cue = stock.crop(box)
        if shape == "ellipse":
            cue = masked(cue, ellipse_mask(cue.size))
        icon.alpha_composite(cue, at)
    return icon


def argb8888(icon: Image.Image) -> bytes:
    """LVGL 9 ARGB8888: B, G, R, A in memory, as upstream's png_to_lvgl_argb_bin.py writes it."""
    return icon.tobytes("raw", "BGRA")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--png", type=Path, help="also write the icons as PNG files here")
    args = parser.parse_args(argv)
    for state in STATES:
        icon = closeup(stock_icon(state), state)
        out = REPO / ASSETS / f"cat_{state}_argb8888.bin"
        out.write_bytes(argb8888(icon))
        print(out.relative_to(REPO))
        if args.png:
            args.png.mkdir(parents=True, exist_ok=True)
            icon.save(args.png / f"cat_{state}.png")
    return 0


if __name__ == "__main__":
    sys.exit(main())
