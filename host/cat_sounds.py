#!/usr/bin/env python3
"""Render cat-inspired stick sounds (a wake-up and a purr) as WAV files, to listen to before any firmware.

    host/cat_sounds.py DIR               write DIR/<sound>.wav (as the stick plays it) and
                                         DIR/<sound>.speaker.wav (the same through a 450 Hz high-pass)
    host/cat_sounds.py DIR --play NAME   also play DIR/NAME.speaker.wav with afplay

The StickS3's 1 W speaker plays nothing below about 450 Hz, so a purr's real 25-150 Hz fundamental is
lost on it. What the ear still hears is the 25 Hz pulsing (a purr is bursts, not a tone), so the purrs
here gate a 600-1300 Hz sound with 25 Hz pulses, and a laptop preview would mislead without the
`.speaker.wav` copy, which cuts the bass the same way. Every sound is peak-normalised to 0.6, the
firmware's tone amplitude.

Plain standard library, 16 kHz mono PCM16 as `AUDIO_OUTPUT_SAMPLE_RATE`: each generator is a few multiplies
per sample, so the firmware can run the same recipe in C, chunk by chunk, with no audio file.
"""

import argparse
import math
import random
import struct
import subprocess
import sys
import wave
from pathlib import Path

SAMPLE_RATE = 16000  # AUDIO_OUTPUT_SAMPLE_RATE
PEAK = 0.6  # sound.c's AMPLITUDE
TWO_PI = 2.0 * math.pi


def _n(ms):
    return int(ms * SAMPLE_RATE / 1000)


def _fade(i, total, fade):
    """Raised-cosine edge: 0 at the ends, 1 inside."""
    if i < fade:
        return 0.5 - 0.5 * math.cos(math.pi * i / fade)
    if i >= total - fade:
        return 0.5 - 0.5 * math.cos(math.pi * (total - 1 - i) / fade)
    return 1.0


def glide(f0, f1, ms, harmonics=(1.0, 0.45, 0.2), fade_ms=20, roll_hz=0.0, roll_depth=0.0,
          vibrato_hz=0.0, vibrato_cents=0.0):
    """A mew: a sine and its harmonics sliding from f0 to f1 (exponentially, as pitch is heard).

    `roll_hz` gates the amplitude (a rolled r, the "brrp" of a cat greeting) and `vibrato_*` wobbles the pitch.
    """
    total = _n(ms)
    fade = min(_n(fade_ms), total // 2)
    norm = sum(harmonics)
    phase = 0.0
    out = []
    for i in range(total):
        t = i / SAMPLE_RATE
        f = f0 * (f1 / f0) ** (i / max(total - 1, 1))
        if vibrato_hz:
            f *= 2.0 ** (vibrato_cents / 1200.0 * math.sin(TWO_PI * vibrato_hz * t))
        phase += TWO_PI * f / SAMPLE_RATE
        s = sum(a * math.sin(phase * (k + 1)) for k, a in enumerate(harmonics)) / norm
        env = _fade(i, total, fade)
        if roll_hz:
            env *= 1.0 - roll_depth * (0.5 + 0.5 * math.cos(TWO_PI * roll_hz * t))
        out.append(s * env)
    return out


def silence(ms):
    return [0.0] * _n(ms)


class Purr:
    """Endless purr, generated sample by sample (so the firmware can loop it with no buffer).

    A purr is a burst train at 20-30 Hz. Each burst is a damped ringing: noise through a 2-pole resonator
    (`noisy`) or a stack of harmonics (`tonal`), shaped by a pulse `sharpness` (1 is a soft sine
    swell, higher is a clap). The level breathes: it swells and fades once every `breath_s` seconds
    between `floor` and 1, and the pulse rate drifts a little with it.
    """

    def __init__(self, rate_hz, ring_hz, q=5.0, sharpness=2.0, breath_s=2.6, floor=0.35, tonal=False,
                 seed=1):
        self.rate = rate_hz
        self.sharpness = sharpness
        self.breath = breath_s
        self.floor = floor
        self.tonal = tonal
        self.rng = random.Random(seed)
        # 2-pole resonator (RBJ band-pass, constant 0 dB peak): y = b0 x - a1 y1 - a2 y2
        w0 = TWO_PI * ring_hz / SAMPLE_RATE
        alpha = math.sin(w0) / (2.0 * q)
        a0 = 1.0 + alpha
        self.b0 = alpha / a0
        self.a1 = -2.0 * math.cos(w0) / a0
        self.a2 = (1.0 - alpha) / a0
        self.y1 = self.y2 = 0.0
        self.ring_phase = 0.0
        self.ring_step = TWO_PI * ring_hz / SAMPLE_RATE
        self.pulse_phase = 0.0
        self.i = 0

    def samples(self, count):
        out = []
        for _ in range(count):
            t = self.i / SAMPLE_RATE
            breath = self.floor + (1.0 - self.floor) * math.sin(math.pi * t / self.breath) ** 2
            rate = self.rate * (0.9 + 0.2 * breath)
            self.pulse_phase += rate / SAMPLE_RATE
            self.pulse_phase -= int(self.pulse_phase)
            # one burst per cycle: a fast rise, a slower fall
            pulse = math.sin(math.pi * self.pulse_phase) ** self.sharpness
            if self.tonal:
                self.ring_phase += self.ring_step
                x = sum(math.sin(self.ring_phase * k) / k for k in (1, 2, 3, 4, 5)) / 2.2
            else:
                n = self.rng.uniform(-1.0, 1.0)
                x = self.b0 * n * 6.0 - self.a1 * self.y1 - self.a2 * self.y2
                self.y2, self.y1 = self.y1, x
            out.append(x * pulse * breath)
            self.i += 1
        return out


def purr(seconds, **kwargs):
    return Purr(**kwargs).samples(_n(seconds * 1000))


# --- the candidates -----------------------------------------------------------------------------

def wake_trill():
    """The "brrp-brrp?" a cat greets with: two rolled rising chirps."""
    return (glide(480, 900, 190, roll_hz=26, roll_depth=0.7)
            + silence(60)
            + glide(560, 1050, 150, roll_hz=26, roll_depth=0.7))


def wake_yawn():
    """"Mrrr-ow": a slow rise with a wobbling peak, then a fall. About 0.8 s."""
    return (glide(380, 880, 260, harmonics=(1.0, 0.6, 0.3), fade_ms=60, roll_hz=24, roll_depth=0.45)
            + glide(880, 880, 120, harmonics=(1.0, 0.6, 0.3), fade_ms=1, vibrato_hz=5.5, vibrato_cents=45)
            + glide(880, 520, 320, harmonics=(1.0, 0.5, 0.2), fade_ms=100))


def wake_purr_chirp():
    """A purr that swells from nothing, then a small questioning chirp."""
    swell = [s * math.sin(0.5 * math.pi * i / _n(450)) ** 2
             for i, s in enumerate(purr(0.45, rate_hz=25, ring_hz=700, q=5, breath_s=9, floor=1.0))]
    return swell + silence(40) + glide(600, 1000, 110, roll_hz=0)


def purr_soft():
    return purr(7.8, rate_hz=24, ring_hz=600, q=4, sharpness=2, breath_s=2.6, floor=0.4)


def purr_bright():
    return purr(7.8, rate_hz=28, ring_hz=950, q=6, sharpness=3, breath_s=2.2, floor=0.5)


def purr_hum():
    return purr(7.8, rate_hz=25, ring_hz=165, sharpness=1.5, breath_s=2.8, floor=0.45, tonal=True)


SOUNDS = {
    "wake-trill": wake_trill,
    "wake-yawn": wake_yawn,
    "wake-purr-chirp": wake_purr_chirp,
    "purr-soft": purr_soft,
    "purr-bright": purr_bright,
    "purr-hum": purr_hum,
}


# --- output ---------------------------------------------------------------------------------------

def high_pass(samples, cutoff_hz=450.0, q=0.7071, sections=2):
    """The stick's speaker, roughly: a 2nd-order high-pass per section (RBJ), cascaded."""
    w0 = TWO_PI * cutoff_hz / SAMPLE_RATE
    alpha = math.sin(w0) / (2.0 * q)
    cs = math.cos(w0)
    a0 = 1.0 + alpha
    b0, b1, b2 = (1.0 + cs) / 2.0 / a0, -(1.0 + cs) / a0, (1.0 + cs) / 2.0 / a0
    a1, a2 = -2.0 * cs / a0, (1.0 - alpha) / a0
    for _ in range(sections):
        x1 = x2 = y1 = y2 = 0.0
        out = []
        for x in samples:
            y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
            x2, x1, y2, y1 = x1, x, y1, y
            out.append(y)
        samples = out
    return samples


def normalise(samples, peak=PEAK):
    top = max(abs(s) for s in samples) or 1.0
    return [s * peak / top for s in samples]


def write_wav(path, samples):
    pcm = struct.pack(f"<{len(samples)}h", *(max(-32768, min(32767, round(s * 32767))) for s in samples))
    with wave.open(str(path), "wb") as f:
        f.setnchannels(1)
        f.setsampwidth(2)
        f.setframerate(SAMPLE_RATE)
        f.writeframes(pcm)


def main(argv=None):
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n\n")[0])
    parser.add_argument("dir", type=Path, help="where the WAV files go (created if missing)")
    parser.add_argument("--play", metavar="NAME", choices=sorted(SOUNDS), help="play NAME.speaker.wav with afplay")
    args = parser.parse_args(argv)
    args.dir.mkdir(parents=True, exist_ok=True)
    for name, make in SOUNDS.items():
        plain = normalise(make())
        write_wav(args.dir / f"{name}.wav", plain)
        # the high-pass loses energy, so bring its copy back to the same peak: loudness stays comparable
        write_wav(args.dir / f"{name}.speaker.wav", normalise(high_pass(plain)))
        print(f"{name}: {len(plain) / SAMPLE_RATE:.2f} s")
    if args.play:
        subprocess.run(["afplay", str(args.dir / f"{args.play}.speaker.wav")], check=False)
    return 0


if __name__ == "__main__":
    sys.exit(main())
