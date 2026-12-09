#!/usr/bin/env python3
"""Split, convert and clean recordings into the stick's sound format, one WAV per sound.

    host/sound_prep.py SRC_DIR OUT_DIR              process every audio file in SRC_DIR
    host/sound_prep.py SRC_DIR OUT_DIR --only meow  only the files whose name contains "meow"

Each source is decoded by ffmpeg to 16 kHz mono (the stick's `AUDIO_OUTPUT_SAMPLE_RATE`) with a 70 Hz
high-pass for DC and handling rumble, then cut at its silences into separate sounds: a sound is a run of
10 ms frames more than 10 dB over the file's noise floor and within 40 dB of its loudest frame, its edges
then pulled in to within 30 dB of its own peak; gaps shorter than `--gap-ms` do not split it and runs
shorter than `--min-ms` are dropped as clicks. A file whose loudest frame is under 25 dB over its noise
floor is noisy: it is decoded again through ffmpeg's FFT denoiser (12 dB off, `--denoise`), except a purr,
which the denoiser would take for noise. Every sound gets 30 ms before and 80 ms after it, an 8 ms fade in,
a 30 ms fade out, and its peak at -1 dBFS (the firmware's volume setting turns it down).

OUT_DIR gets, for a source `ID__author__title.ext`:

    ID-title-NN.wav            16 kHz mono PCM16, one per sound
    speaker/ID-title-NN.wav    the same through a 450 Hz high-pass at the same peak: what the 1 W speaker
                               plays (see cat_sounds.py), so a purr's lost body is heard before it is used
    manifest.json              per sound: source, author, a hint from the title, start, end, length, level,
                               signal-to-noise (of the source, before denoising), `weak` (under 12 dB or
                               under 0.12 s), whether the file start or end cut it, whether it was denoised
                               and the share of clipped samples of the source
    sheet-N.png                the sources' waveforms with the sounds shaded, to check the cuts by eye

The originals are never touched. Needs ffmpeg on PATH, numpy, scipy and Pillow.
"""

import argparse
import json
import re
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np
from scipy.signal import butter, sosfilt

SAMPLE_RATE = 16000  # AUDIO_OUTPUT_SAMPLE_RATE
FRAME = SAMPLE_RATE // 100  # 10 ms
PEAK = 10 ** (-1 / 20)  # -1 dBFS
SPEAKER_CUTOFF_HZ = 450
NOISY_DB = 25  # a file whose loudest frame is less than this over its noise floor is noisy
WEAK_SNR_DB = 12  # a sound this close to its file's noise floor, or shorter than WEAK_LENGTH_S, is flagged weak
WEAK_LENGTH_S = 0.12
EXTENSIONS = {".wav", ".flac", ".mp3", ".m4a", ".aiff", ".aif", ".ogg"}
# The first keyword found in a title is its hint, so the order matters ("cat-purring-close-up": purr).
HINTS = (
    ("purr", "purr"), ("chirp", "chirp"), ("howl", "howl"), ("heat", "call"), ("cry", "cry"), ("sad", "cry"),
    ("beg", "beg"), ("nag", "nag"), ("hungry", "call"), ("swallow", "breath"), ("breath", "breath"),
    ("kick", "kick"), ("picked", "pickup"), ("meow", "meow"), ("miau", "meow"),
)


def ms(value):
    return int(value * SAMPLE_RATE / 1000)


def decode(path, denoise_db=None):
    """The file as float32 mono at 16 kHz, high-passed at 70 Hz (ffmpeg's resampler does the rate).

    `denoise_db` is the file's noise floor: ffmpeg's FFT denoiser then takes 12 dB off steady noise at
    that level. It treats a purr as noise too, so purrs are never denoised.
    """
    filters = "highpass=f=70"
    if denoise_db is not None:
        filters += f",afftdn=nr=12:nf={max(-80, min(-20, round(denoise_db)))}"
    cmd = ["ffmpeg", "-v", "error", "-i", str(path), "-vn", "-ac", "1", "-ar", str(SAMPLE_RATE),
           "-af", filters, "-f", "f32le", "-"]
    run = subprocess.run(cmd, capture_output=True, check=False)
    if run.returncode != 0 or not run.stdout:
        raise RuntimeError(f"ffmpeg could not decode {path.name}: {run.stderr.decode(errors='replace').strip()}")
    return np.frombuffer(run.stdout, dtype="<f4").astype(np.float64)


def frame_db(x):
    n = len(x) // FRAME
    frames = x[:n * FRAME].reshape(n, FRAME)
    return 10 * np.log10(np.mean(frames ** 2, axis=1) + 1e-12)


def find_segments(x, gap_ms=250, min_ms=60, pre_ms=30, post_ms=80, within_db=40, over_floor_db=10,
                  tighten_db=30):
    """The sounds in x as [(start, end, cut_start, cut_end)] sample ranges, with the levels that decided them.

    A sound is found where the level is within `within_db` of the loudest frame (to catch quiet ones), then its
    edges are tightened to within `tighten_db` of its own peak, so a loud sound does not keep its hiss.
    `cut_start` and `cut_end` say the file begins or ends while the sound is still going.
    """
    db = frame_db(x)
    if len(db) == 0:
        return [], {"floor_db": -120.0, "peak_db": -120.0, "threshold_db": -120.0}
    floor = float(np.percentile(db, 10))
    peak = float(db.max())
    threshold = max(floor + over_floor_db, peak - within_db)
    active = db > threshold
    runs = []  # [first frame, last frame + 1]
    start = None
    for i, on in enumerate(active):
        if on and start is None:
            start = i
        elif not on and start is not None:
            runs.append([start, i])
            start = None
    if start is not None:
        runs.append([start, len(active)])
    merged = []
    for run in runs:
        if merged and (run[0] - merged[-1][1]) * 10 < gap_ms:
            merged[-1][1] = run[1]
        else:
            merged.append(run)
    kept = [r for r in merged if (r[1] - r[0]) * 10 >= min_ms]
    cuts = [(a == 0, b == len(active)) for a, b in kept]
    for run in kept:  # tighten each run's edges to its own peak
        loud = np.nonzero(db[run[0]:run[1]] > max(threshold, db[run[0]:run[1]].max() - tighten_db))[0]
        run[0], run[1] = run[0] + int(loud[0]), run[0] + int(loud[-1]) + 1
    segments = []
    for k, (a, b) in enumerate(kept):
        lo = a * FRAME - ms(pre_ms)
        hi = b * FRAME + ms(post_ms)
        if k > 0:  # keep the padding of neighbours from overlapping: meet in the middle of the gap
            lo = max(lo, (kept[k - 1][1] * FRAME + a * FRAME) // 2)
        if k + 1 < len(kept):
            hi = min(hi, (b * FRAME + kept[k + 1][0] * FRAME) // 2)
        segments.append((max(lo, 0), min(hi, len(x)), cuts[k][0], cuts[k][1]))
    return segments, {"floor_db": floor, "peak_db": peak, "threshold_db": threshold}


def finish(segment):
    """Fade the edges and put the peak at -1 dBFS."""
    out = segment.copy()
    fade_in = min(ms(8), len(out) // 4)
    fade_out = min(ms(30), len(out) // 4)
    if fade_in:
        out[:fade_in] *= 0.5 - 0.5 * np.cos(np.pi * np.arange(fade_in) / fade_in)
    if fade_out:
        out[-fade_out:] *= 0.5 + 0.5 * np.cos(np.pi * np.arange(fade_out) / fade_out)
    top = np.max(np.abs(out)) if len(out) else 0.0
    return out * (PEAK / top) if top > 0 else out


def speaker_copy(sound):
    """The sound through a 450 Hz high-pass (4th order), back at the same peak."""
    sos = butter(4, SPEAKER_CUTOFF_HZ, btype="highpass", fs=SAMPLE_RATE, output="sos")
    out = np.asarray(sosfilt(sos, sound))
    top = float(np.max(np.abs(out))) or 1.0
    return out * (PEAK / top)


def write_wav(path, x):
    pcm = np.clip(np.round(x * 32767), -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as f:
        f.setnchannels(1)
        f.setsampwidth(2)
        f.setframerate(SAMPLE_RATE)
        f.writeframes(pcm.tobytes())


def parse_name(path):
    """Freesound's `ID__author__title` names; anything else keeps its whole stem as the title."""
    parts = path.stem.split("__")
    if len(parts) == 3:
        return parts[0], parts[1], parts[2]
    return "", "", path.stem


def slug(text, limit=40):
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")[:limit].strip("-") or "sound"


def hint_for(title):
    low = title.lower()
    for keyword, hint in HINTS:
        if keyword in low:
            return hint
    return ""


def waveform_columns(x, width):
    """The min and max of x in each of `width` columns."""
    edges = np.linspace(0, len(x), width + 1).astype(int)
    edges[-1] = min(edges[-1], len(x))
    starts = edges[:-1]
    starts = np.minimum(starts, len(x) - 1)
    return np.minimum.reduceat(x, starts), np.maximum.reduceat(x, starts)


def process_file(path, out_dir, denoise="auto", **options):
    """Writes the sounds of one source and returns (manifest entries, a drawing record for the sheet).

    `denoise` is "auto" (a steady noise within `NOISY_DB` of the loudest sound is taken out, except from
    purrs), "all" or "off".
    """
    src_id, author, title = parse_name(path)
    hint = hint_for(title)
    raw = decode(path)
    clip = float(np.mean(np.abs(raw) >= 0.98) * 100)
    segments, levels = find_segments(raw, **options)
    noisy = levels["peak_db"] - levels["floor_db"] < NOISY_DB
    denoised = denoise == "all" or (denoise == "auto" and noisy and hint != "purr")
    x = raw
    if denoised:
        x = decode(path, denoise_db=levels["floor_db"])
        segments, _ = find_segments(x, **options)
    stem = f"{src_id}-{slug(title)}" if src_id else slug(title)
    entries = []
    for number, (a, b, cut_start, cut_end) in enumerate(segments, 1):
        sound = finish(x[a:b])
        name = f"{stem}-{number:02d}.wav"
        write_wav(out_dir / name, sound)
        write_wav(out_dir / "speaker" / name, speaker_copy(sound))
        active_db = float(10 * np.log10(np.mean(raw[a:b] ** 2) + 1e-12))  # of the source, before any denoising
        snr = active_db - levels["floor_db"]
        length = (b - a) / SAMPLE_RATE
        entries.append({
            "wav": name, "source": path.name, "id": src_id, "author": author, "title": title,
            "hint": hint, "sound": number, "of": len(segments),
            "start_s": round(a / SAMPLE_RATE, 3), "end_s": round(b / SAMPLE_RATE, 3),
            "length_s": round(length, 3),
            "rms_db": round(float(10 * np.log10(np.mean(sound ** 2) + 1e-12)), 1),
            "snr_db": round(snr, 1),
            "weak": bool(snr < WEAK_SNR_DB or length < WEAK_LENGTH_S),
            "cut_by_file_start": bool(cut_start), "cut_by_file_end": bool(cut_end),
            "denoised": bool(denoised),
            "source_clipped_pct": round(clip, 3),
            "source_length_s": round(len(x) / SAMPLE_RATE, 2),
        })
    draw = {"name": path.name, "length_s": len(x) / SAMPLE_RATE, "columns": waveform_columns(x, 1400),
            "segments": [(a / len(x), b / len(x)) for a, b, _, _ in segments], "denoised": denoised}
    return entries, draw


def write_sheets(draws, out_dir, rows_per_sheet=19):
    from PIL import Image, ImageDraw

    width, row_h, label_h = 1400, 70, 14
    for sheet_no, first in enumerate(range(0, len(draws), rows_per_sheet), 1):
        chunk = draws[first:first + rows_per_sheet]
        img = Image.new("RGB", (width, len(chunk) * (row_h + label_h)), (20, 20, 24))
        pen = ImageDraw.Draw(img, "RGBA")
        for r, d in enumerate(chunk):
            top = r * (row_h + label_h)
            mid = top + label_h + row_h // 2
            pen.text((4, top + 1), f"{d['name'][:70]}   {d['length_s']:.1f} s   {len(d['segments'])} sound(s)"
                     + ("   denoised" if d["denoised"] else ""), fill=(230, 230, 230))
            for a, b in d["segments"]:
                pen.rectangle([a * width, top + label_h, max(b * width, a * width + 1), top + label_h + row_h - 1],
                              fill=(60, 140, 255, 70))
            lo, hi = d["columns"]
            scale = (row_h // 2 - 2) / max(np.max(np.abs(lo)), np.max(hi), 1e-6)
            for c in range(width):
                pen.line([c, mid - hi[c] * scale, c, mid - lo[c] * scale], fill=(120, 220, 140))
        img.save(out_dir / f"sheet-{sheet_no}.png")


def main(argv=None):
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n\n")[0])
    parser.add_argument("src", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--only", metavar="TEXT", help="only the files whose name contains TEXT")
    parser.add_argument("--gap-ms", type=int, default=250, help="silences shorter than this do not split (250)")
    parser.add_argument("--min-ms", type=int, default=60, help="sounds shorter than this are dropped (60)")
    parser.add_argument("--denoise", choices=("auto", "all", "off"), default="auto",
                        help="take steady noise out: auto = only noisy files, never purrs (default)")
    parser.add_argument("--no-sheet", action="store_true", help="do not draw the waveform sheets")
    args = parser.parse_args(argv)

    files = sorted(p for p in args.src.iterdir() if p.suffix.lower() in EXTENSIONS and
                   (not args.only or args.only.lower() in p.name.lower()))
    if not files:
        print(f"no audio files in {args.src}", file=sys.stderr)
        return 1
    (args.out / "speaker").mkdir(parents=True, exist_ok=True)
    manifest, draws, failed = [], [], []
    for path in files:
        try:
            entries, draw = process_file(path, args.out, denoise=args.denoise,
                                         gap_ms=args.gap_ms, min_ms=args.min_ms)
        except RuntimeError as error:
            failed.append(path.name)
            print(f"FAILED {error}", file=sys.stderr)
            continue
        manifest += entries
        draws.append(draw)
        lengths = " ".join(f"{e['length_s']:.2f}" for e in entries[:8]) + (" ..." if len(entries) > 8 else "")
        print(f"{path.name[:58]:58} {draw['length_s']:6.1f} s -> {len(entries):2d} sound(s): {lengths}")
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=1) + "\n")
    if draws and not args.no_sheet:
        write_sheets(draws, args.out)
    print(f"{len(manifest)} sounds from {len(draws)} files, {len(failed)} failed -> {args.out}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
