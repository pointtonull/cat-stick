import json
import shutil
import tempfile
import unittest
import wave
from pathlib import Path

import numpy as np

import sound_prep as sp

RATE = sp.SAMPLE_RATE


def tone(seconds, hz=800, level=0.5):
    t = np.arange(int(seconds * RATE)) / RATE
    return level * np.sin(2 * np.pi * hz * t)


def hiss(seconds, level=0.002, seed=1):
    return level * np.random.default_rng(seed).standard_normal(int(seconds * RATE))


def silence(seconds, level=0.0005, seed=2):
    return hiss(seconds, level, seed)


def write_source(path, x, rate=RATE):
    pcm = np.round(np.clip(x, -1, 1) * 32767).astype("<i2")
    with wave.open(str(path), "wb") as f:
        f.setnchannels(1)
        f.setsampwidth(2)
        f.setframerate(rate)
        f.writeframes(pcm.tobytes())


def read_wav(path):
    with wave.open(str(path)) as f:
        return (f.getnchannels(), f.getsampwidth(), f.getframerate()), f.getnframes()


class FindSegmentsTest(unittest.TestCase):
    def test_two_sounds_separated_by_silence(self):
        x = np.concatenate([silence(0.5), tone(0.4), silence(1.0, seed=3), tone(0.6), silence(0.5, seed=4)])
        segments, _ = sp.find_segments(x)
        self.assertEqual(len(segments), 2)
        (a1, b1, _, _), (a2, b2, _, _) = segments
        self.assertAlmostEqual(a1 / RATE, 0.5 - 0.03, delta=0.03)
        self.assertAlmostEqual(b2 / RATE, 2.5 + 0.08, delta=0.03)
        self.assertLessEqual(b1, a2)

    def test_a_short_gap_does_not_split(self):
        x = np.concatenate([silence(0.3), tone(0.4), silence(0.15, seed=3), tone(0.4), silence(0.3, seed=4)])
        self.assertEqual(len(sp.find_segments(x)[0]), 1)
        self.assertEqual(len(sp.find_segments(x, gap_ms=100)[0]), 2)

    def test_a_click_is_dropped(self):
        x = np.concatenate([silence(0.5), tone(0.03), silence(0.5, seed=3), tone(0.5), silence(0.5, seed=4)])
        self.assertEqual(len(sp.find_segments(x)[0]), 1)

    def test_a_quiet_sound_is_found_beside_a_loud_one(self):
        x = np.concatenate([silence(0.5), tone(0.5, level=0.8), silence(0.8, seed=3),
                            tone(0.4, level=0.02), silence(0.5, seed=4)])
        self.assertEqual(len(sp.find_segments(x)[0]), 2)

    def test_edges_are_tightened_to_the_sounds_own_peak(self):
        # a loud tone with a long, much quieter tail (about -34 dB): the tail is not kept whole
        x = np.concatenate([silence(0.3), tone(0.4, level=0.8), tone(1.0, level=0.016), silence(0.3, seed=3)])
        (a, b, _, _), = sp.find_segments(x)[0]
        self.assertLess((b - a) / RATE, 1.0)

    def test_a_sound_running_into_the_file_end_is_flagged(self):
        x = np.concatenate([silence(0.5), tone(0.4), silence(0.5, seed=3), tone(0.4)])
        first, second = sp.find_segments(x)[0]
        self.assertEqual((first[2], first[3]), (False, False))
        self.assertEqual((second[2], second[3]), (False, True))

    def test_silence_alone_gives_nothing_loud(self):
        self.assertEqual(sp.find_segments(np.zeros(0))[0], [])


class FinishTest(unittest.TestCase):
    def test_peak_is_minus_one_dbfs_and_the_edges_fade(self):
        out = sp.finish(tone(0.5, level=0.2))
        self.assertAlmostEqual(float(np.max(np.abs(out))), sp.PEAK, places=6)
        self.assertLess(abs(out[0]), 0.01)
        self.assertLess(abs(out[-1]), 0.01)

    def test_does_not_touch_its_input(self):
        x = tone(0.2)
        before = x.copy()
        sp.finish(x)
        np.testing.assert_array_equal(x, before)

    def test_empty_and_silent_input(self):
        self.assertEqual(len(sp.finish(np.zeros(0))), 0)
        self.assertEqual(float(np.max(np.abs(sp.finish(np.zeros(800))))), 0.0)

    def test_speaker_copy_cuts_the_bass_and_keeps_the_peak(self):
        low = sp.speaker_copy(tone(0.5, hz=100) + tone(0.5, hz=1500, level=0.05))
        spectrum = np.abs(np.fft.rfft(low))
        freqs = np.fft.rfftfreq(len(low), 1 / RATE)
        self.assertLess(spectrum[np.argmin(abs(freqs - 100))], 0.1 * spectrum[np.argmin(abs(freqs - 1500))])
        self.assertAlmostEqual(float(np.max(np.abs(low))), sp.PEAK, places=6)


class NamesTest(unittest.TestCase):
    def test_freesound_names_split_into_id_author_title(self):
        self.assertEqual(sp.parse_name(Path("106730__crunchynut__cat-purring.wav")),
                         ("106730", "crunchynut", "cat-purring"))
        self.assertEqual(sp.parse_name(Path("kali_meow.wav")), ("", "", "kali_meow"))

    def test_slug(self):
        self.assertEqual(sp.slug("Cat Purring (close-up)!"), "cat-purring-close-up")
        self.assertEqual(sp.slug("!!!"), "sound")
        self.assertLessEqual(len(sp.slug("a" * 100)), 40)

    def test_the_first_keyword_gives_the_hint(self):
        self.assertEqual(sp.hint_for("cat-purring-close-up"), "purr")
        self.assertEqual(sp.hint_for("cat-bird-chirp"), "chirp")
        self.assertEqual(sp.hint_for("young-female-cat-in-heat"), "call")
        self.assertEqual(sp.hint_for("cat-02"), "")


@unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg")
class ProcessTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.src = Path(self._tmp.name) / "src"
        self.out = Path(self._tmp.name) / "out"
        self.src.mkdir()
        (self.out / "speaker").mkdir(parents=True)

    def two_meows(self, name, rate=22050, noise=0.0005):
        x = np.concatenate([silence(0.5, noise), tone(0.5), silence(1.0, noise, 3), tone(0.7, hz=600),
                            silence(0.5, noise, 4)])
        if rate != RATE:  # the same sound sampled at another rate
            x = np.interp(np.linspace(0, len(x) - 1, round(len(x) * rate / RATE)), np.arange(len(x)), x)
        path = self.src / name
        write_source(path, x, rate)
        return path

    def test_splits_resamples_and_writes_both_copies(self):
        path = self.two_meows("42__someone__two-meows.wav")
        entries, draw = sp.process_file(path, self.out)
        self.assertEqual([e["wav"] for e in entries], ["42-two-meows-01.wav", "42-two-meows-02.wav"])
        for e in entries:
            for folder in (self.out, self.out / "speaker"):
                self.assertEqual(read_wav(folder / e["wav"])[0], (1, 2, 16000))
        self.assertEqual(entries[0]["author"], "someone")
        self.assertEqual(entries[0]["of"], 2)
        self.assertAlmostEqual(entries[0]["source_length_s"], 3.2, places=1)
        self.assertEqual(len(draw["segments"]), 2)

    def test_the_original_is_not_touched(self):
        path = self.two_meows("a__b__c.wav")
        before = path.read_bytes()
        sp.process_file(path, self.out)
        self.assertEqual(path.read_bytes(), before)

    def test_a_noisy_file_is_denoised_but_a_clean_one_and_a_purr_are_not(self):
        noisy = sp.process_file(self.two_meows("1__a__meow-noisy.wav", noise=0.03), self.out)[0]
        self.assertTrue(all(e["denoised"] for e in noisy))
        clean = sp.process_file(self.two_meows("2__a__meow-clean.wav"), self.out)[0]
        self.assertFalse(any(e["denoised"] for e in clean))
        purr = sp.process_file(self.two_meows("3__a__purring-noisy.wav", noise=0.03), self.out)[0]
        self.assertFalse(any(e["denoised"] for e in purr))
        off = sp.process_file(self.two_meows("4__a__meow-noisy-off.wav", noise=0.03), self.out, denoise="off")[0]
        self.assertFalse(any(e["denoised"] for e in off))

    def test_a_sound_close_to_the_noise_is_flagged_weak(self):
        x = np.concatenate([silence(0.5, 0.01), tone(0.4, level=0.8), silence(1.0, 0.01, 3),
                            tone(0.4, hz=900, level=0.05), silence(0.5, 0.01, 4)])
        write_source(self.src / "1__a__weak.wav", x)
        entries = sp.process_file(self.src / "1__a__weak.wav", self.out, denoise="off")[0]
        self.assertEqual([e["weak"] for e in entries], [False, True])

    def test_main_writes_the_manifest_and_skips_other_files(self):
        self.two_meows("9__x__meow.wav")
        (self.src / "notes.txt").write_text("not audio")
        self.assertEqual(sp.main([str(self.src), str(self.out), "--no-sheet"]), 0)
        manifest = json.loads((self.out / "manifest.json").read_text())
        self.assertEqual({e["source"] for e in manifest}, {"9__x__meow.wav"})
        self.assertFalse(list(self.out.glob("sheet-*.png")))

    def test_main_draws_sheets_and_reports_a_file_it_cannot_decode(self):
        self.two_meows("9__x__meow.wav")
        (self.src / "10__y__broken.mp3").write_bytes(b"not an mp3")
        self.assertEqual(sp.main([str(self.src), str(self.out)]), 1)
        self.assertTrue((self.out / "sheet-1.png").exists())
        manifest = json.loads((self.out / "manifest.json").read_text())
        self.assertEqual({e["source"] for e in manifest}, {"9__x__meow.wav"})

    def test_main_with_no_audio_files_fails(self):
        self.assertEqual(sp.main([str(self.src), str(self.out)]), 1)

    def test_only_filters_by_name(self):
        self.two_meows("9__x__meow.wav")
        self.two_meows("8__x__purr.wav")
        self.assertEqual(sp.main([str(self.src), str(self.out), "--only", "purr", "--no-sheet"]), 0)
        manifest = json.loads((self.out / "manifest.json").read_text())
        self.assertEqual({e["source"] for e in manifest}, {"8__x__purr.wav"})


if __name__ == "__main__":
    unittest.main()
