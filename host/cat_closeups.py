#!/usr/bin/env python3
"""Reframe the status cats as full-width close-ups with their state's sign as a badge.

    host/cat_closeups.py                 rewrite firmware/boards/shared/ui_status/assets/cat_*_argb8888.bin
    host/cat_closeups.py --png DIR       also write each icon as DIR/cat_<state>.png, to look at

The stock icons show the whole cat at 112x112, small on the StickS3's 1.14" screen. This keeps only
the cat (the sticker's signs, sound waves and bubbles are cut away), enlarges its face about 2.6x into
a 135x196 frame that spans the screen's width from under the status bar to the screen's bottom
padding, fades the frame's top edge and its lower part into the background (the status text is drawn
over that fade), and pastes the sign the crop cuts off (Bluetooth, thought bubble, zzz, "!") back at
1.6x in the top right corner. Recording is framed closer still, about 3.1x on the left 60 % of its
head, so its left headphone is its sign; Ready needs none. The frame size must match CAT_ICON_W and
CAT_ICON_H in ui_status_icons.c.

The source is always the stock art as committed upstream (the fork's base commit, read with `git show`),
so running this again gives the same bytes. Upstream never published the larger sprite sheet the icons
were cut from, so 112 px is the best source there is. Needs Pillow.
"""

import argparse
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter

SIZE = 112  # the stock icons' side
W, H = 135, 196  # the frame: the screen's width, from y 26 (under the status bar) to y 222
FACE_Y = 73  # the frame's row on the face's centre
REPO = Path(__file__).resolve().parent.parent
ASSETS = "firmware/boards/shared/ui_status/assets"
STOCK = "8a76198e562f14295e9d8cddb8f62c6e667c74cd"  # upstream firmware-m5stack_stick_s3-v0.6.4, the base of this fork
STATES = ("pairing", "ready", "listening", "thinking", "resting", "error")

# The face in the stock icon, in its pixels: left, top, side. The frame's width is `side` stock
# pixels, centred on the face, and the face's centre falls on its row FACE_Y.
CROPS = {
    "pairing": (37, 33, 52),
    "ready": (21, 25, 52),
    "listening": (18.5, 31.5, 44),  # the head's left 60 %, the left headphone at the edge, the nose near the other
    "thinking": (33, 36, 52),
    "resting": (11, 50, 52),
    "error": (18, 37, 52),
}

# Stock art that touches the cat's outline and so survives the flood fill: the Bluetooth sign, the
# sound waves, the thought bubble's trail, Ready's ring. "green" clears greenish pixels inside the box.
ERASE = {
    "pairing": [("rect", (0, 0, 111, 28)), ("rect", (0, 0, 36, 55)), ("rect", (0, 0, 46, 32))],
    "ready": [("green", (66, 60, 111, 111))],
    "listening": [("rect", (0, 38, 20, 70)), ("rect", (94, 38, 111, 70))],
    "thinking": [
        ("rect", (0, 0, 43, 33)),
        ("rect", (43, 0, 52, 26)),
        ("ellipse", (33, 32, 43, 45)),
        ("rect", (20, 33, 34, 41)),
    ],
}

# The sign cut out of the stock icon (left, top, right, bottom) and its mask shape.
CUES = {
    "pairing": ((18, 9, 47, 38), "ellipse"),
    "thinking": ((10, 1, 52, 35), "ellipse"),
    "resting": ((62, 3, 92, 39), "rect"),
    "error": ((74, 5, 103, 34), "ellipse"),
}
BADGE_SCALE = 1.6
BADGE_MARGIN = 2
FADE_TOP, FADE_BOTTOM = 6, 56  # rows over which the frame fades into the background


def stock_icon(state: str) -> Image.Image:
    path = f"{ASSETS}/cat_{state}_argb8888.bin"
    raw = subprocess.run(
        ["git", "-C", str(REPO), "show", f"{STOCK}:{path}"], check=True, capture_output=True
    ).stdout
    return Image.frombytes("RGBA", (SIZE, SIZE), raw, "raw", "BGRA")


def ellipse_mask(size: tuple[int, int]) -> Image.Image:
    """Antialiased ellipse filling `size`, drawn at 4x."""
    w, h = size
    big = Image.new("L", (w * 4, h * 4), 0)
    ImageDraw.Draw(big).ellipse((0, 0, w * 4 - 1, h * 4 - 1), fill=255)
    return big.resize((w, h), Image.Resampling.LANCZOS)


def masked(image: Image.Image, mask: Image.Image) -> Image.Image:
    alpha = Image.new("L", image.size, 0)
    alpha.paste(image.getchannel("A"), mask=mask)
    out = image.copy()
    out.putalpha(alpha)
    return out


def cat_only(stock: Image.Image, state: str) -> Image.Image:
    """The sticker blob under the face (the cat), without the signs, waves and bubbles around it."""
    left, top, side = CROPS[state]
    solid = stock.getchannel("A").point(lambda a: 255 if a > 24 else 0)
    ImageDraw.floodfill(solid, (int(left + side // 2), int(top + side // 2)), 128)  # a crop may sit on a half pixel
    keep = solid.point(lambda v: 255 if v == 128 else 0).filter(ImageFilter.MaxFilter(5))
    draw = ImageDraw.Draw(keep)
    for shape, (x0, y0, x1, y1) in ERASE.get(state, ()):
        if shape == "green":
            for y in range(y0, y1):
                for x in range(x0, x1):
                    r, g, b, _a = stock.getpixel((x, y))
                    if g > r - 8 and g > b:
                        keep.putpixel((x, y), 0)
        elif shape == "rect":
            draw.rectangle((x0, y0, x1, y1), fill=0)
        else:
            draw.ellipse((x0, y0, x1, y1), fill=0)
    return masked(stock, keep)


def fade(icon: Image.Image) -> Image.Image:
    """Smoothstep the alpha to 0 over the top FADE_TOP and bottom FADE_BOTTOM rows."""
    ramp = Image.new("L", icon.size, 255)
    for y in range(icon.height):
        t = 1.0
        if y >= icon.height - FADE_BOTTOM:
            t = (icon.height - 1 - y) / FADE_BOTTOM
        elif y < FADE_TOP:
            t = (y + 1) / FADE_TOP
        ramp.paste(round(255 * t * t * (3 - 2 * t)), (0, y, icon.width, y + 1))
    return masked(icon, ramp)


def closeup(stock: Image.Image, state: str) -> Image.Image:
    left, top, side = CROPS[state]
    cx, cy = left + side / 2, top + side / 2
    scale = side / W  # stock pixels per frame pixel
    # Pad the cat so a frame reaching past the stock icon's edge stays transparent there.
    canvas = Image.new("RGBA", (SIZE * 3, SIZE * 3), (0, 0, 0, 0))
    canvas.alpha_composite(cat_only(stock, state), (SIZE, SIZE))
    x0, y0 = cx - side / 2 + SIZE, cy - FACE_Y * scale + SIZE
    box = (x0, y0, x0 + side, y0 + H * scale)
    icon = fade(canvas.resize((W, H), Image.Resampling.LANCZOS, box=box))
    if state in CUES:
        cue_box, shape = CUES[state]
        cue = stock.crop(cue_box)
        if shape == "ellipse":
            cue = masked(cue, ellipse_mask(cue.size))
        size = (round(cue.width * BADGE_SCALE), round(cue.height * BADGE_SCALE))
        cue = cue.resize(size, Image.Resampling.LANCZOS)
        icon.alpha_composite(cue, (W - cue.width - BADGE_MARGIN, BADGE_MARGIN))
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
