import math
import tempfile
import unittest
import wave
from pathlib import Path

import cat_sounds as cs


def envelope_rate(samples, lo=10, hi=60, step=97):
    """The strongest amplitude-modulation rate between lo and hi Hz, by a DFT of the rectified signal's
    means over `step` samples (97 is one period of the hum's 165 Hz, so its carrier averages out)."""
    rate = cs.SAMPLE_RATE / step
    env =[sum(abs(s) for s in samples[i:i + step]) / step for i in range(0, len(samples) - step, step)]
    mean = sum(env) / len(env)
    env = [e - mean for e in env]
    best, best_mag = 0, 0.0
    for hz in range(lo, hi + 1):
        re = sum(e * math.cos(2 * math.pi * hz * k / rate) for k, e in enumerate(env))
        im = sum(e * math.sin(2 * math.pi * hz * k / rate) for k, e in enumerate(env))
        mag = math.hypot(re, im)
        if mag > best_mag:
            best, best_mag = hz, mag
    return best


class CatSoundsTest(unittest.TestCase):
    def test_every_sound_is_peak_normalised_and_finite(self):
        for name, make in cs.SOUNDS.items():
            with self.subTest(name):
                out = cs.normalise(make())
                self.assertTrue(all(math.isfinite(s) for s in out))
                self.assertAlmostEqual(max(abs(s) for s in out), cs.PEAK, places=6)

    def test_sounds_are_deterministic(self):
        self.assertEqual(cs.purr_soft()[:2000], cs.purr_soft()[:2000])

    def test_wakes_are_under_a_second_and_start_and_end_quiet(self):
        for name in ("wake-trill", "wake-yawn", "wake-purr-chirp"):
            with self.subTest(name):
                out = cs.SOUNDS[name]()
                self.assertLess(len(out) / cs.SAMPLE_RATE, 1.0)
                self.assertLess(abs(out[0]), 0.01)
                self.assertLess(abs(out[-1]), 0.01)

    def test_purr_pulses_near_25_hz(self):
        for name in ("purr-soft", "purr-hum"):
            with self.subTest(name):
                out = cs.high_pass(cs.SOUNDS[name]())
                self.assertTrue(22 <= envelope_rate(out) <= 31, envelope_rate(out))

    def test_purr_is_one_stream_whatever_the_chunking(self):
        a = cs.Purr(rate_hz=25, ring_hz=600).samples(1000)
        b = cs.Purr(rate_hz=25, ring_hz=600)
        self.assertEqual(a, b.samples(300) + b.samples(700))

    def test_purr_breath_repeats(self):
        # the level at the start of two breaths is the same, so a loop has no step
        p = cs.Purr(rate_hz=25, ring_hz=165, tonal=True, breath_s=2.0, floor=0.4)
        first = p.samples(cs.SAMPLE_RATE * 2)
        rms = lambda xs: math.sqrt(sum(x * x for x in xs) / len(xs))
        second = p.samples(cs.SAMPLE_RATE * 2)
        self.assertAlmostEqual(rms(first[:800]), rms(second[:800]), delta=0.05)

    def test_high_pass_cuts_the_bass(self):
        tone = [math.sin(2 * math.pi * 100 * i / cs.SAMPLE_RATE) for i in range(4000)]
        rms = lambda xs: math.sqrt(sum(x * x for x in xs) / len(xs))
        self.assertLess(rms(cs.high_pass(tone)[2000:]), 0.05 * rms(tone))

    def test_main_writes_both_wavs_for_each_sound(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(cs.main([d]), 0)
            for name in cs.SOUNDS:
                for suffix in (".wav", ".speaker.wav"):
                    with wave.open(str(Path(d) / (name + suffix))) as f:
                        self.assertEqual((f.getnchannels(), f.getsampwidth(), f.getframerate()), (1, 2, 16000))


if __name__ == "__main__":
    unittest.main()
