"""Runs the firmware's own WAV parser (components/sound/clip.c) on the embedded clips and on bad input."""

import shutil
import struct
import subprocess
import tempfile
import unittest
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOUND = ROOT / "firmware" / "components" / "sound"
CLIPS = sorted((SOUND / "clips").glob("*.wav"))


def riff(chunks):
    body = b"WAVE" + b"".join(chunks)
    return b"RIFF" + struct.pack("<I", len(body)) + body


def chunk(tag, payload, size=None):
    pad = b"\0" if len(payload) % 2 else b""
    return tag + struct.pack("<I", len(payload) if size is None else size) + payload + pad


def fmt(rate=16000, channels=1, bits=16, tag=1):
    block = channels * bits // 8
    return chunk(b"fmt ", struct.pack("<HHIIHH", tag, channels, rate, rate * block, block, bits))


def pcm(*samples):
    return struct.pack("<%dh" % len(samples), *samples)


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class ClipParseTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls._tmp.name)
        cls.exe = cls.dir / "clip_check"
        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
             f"-I{SOUND / 'include'}", str(Path(__file__).with_name("clip_check.c")), str(SOUND / "clip.c"),
             "-o", str(cls.exe)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def check_many(self, blobs, rate=16000):
        """One run of the harness (the sanitizers make a start slow): the answer line of each blob, split."""
        paths = []
        for n, data in enumerate(blobs):
            paths.append(self.dir / f"input-{n}.wav")
            paths[-1].write_bytes(data)
        run = subprocess.run([str(self.exe), str(rate), *map(str, paths)], capture_output=True, text=True)
        self.assertEqual((run.returncode, run.stderr), (0, ""))  # a sanitizer abort lands here
        lines = run.stdout.splitlines()
        self.assertEqual(len(lines), len(blobs))
        return [line.split() for line in lines]

    def check(self, data, rate=16000):
        return self.check_many([data], rate)[0]

    def test_there_are_clips_to_check(self):
        self.assertGreaterEqual(len(CLIPS), 11)

    def test_every_embedded_clip_parses_like_python_reads_it(self):
        answers = self.check_many([path.read_bytes() for path in CLIPS])
        for path, answer in zip(CLIPS, answers):
            with self.subTest(path.name), wave.open(str(path)) as f:
                samples = struct.unpack("<%dh" % f.getnframes(), f.readframes(f.getnframes()))
                status, count, peak, first, last, _ = answer
                self.assertEqual(status, "ok")
                self.assertEqual(
                    (int(count), int(peak), int(first), int(last)),
                    (len(samples), max(abs(s) for s in samples), samples[0], samples[-1]),
                )

    def test_a_clip_is_loud_enough_to_scale(self):
        answers = self.check_many([path.read_bytes() for path in CLIPS])
        for path, answer in zip(CLIPS, answers):
            with self.subTest(path.name):
                self.assertGreater(int(answer[2]), 1000)

    def test_the_samples_are_read_little_endian_and_signed(self):
        status, count, peak, first, last, offset = self.check(riff([fmt(), chunk(b"data", pcm(-32768, 1, 258, -2))]))
        self.assertEqual((status, count, peak, first, last, offset), ("ok", "4", "32768", "-32768", "-2", "44"))

    def test_other_chunks_are_skipped_including_odd_sized_ones(self):
        data = riff([chunk(b"LIST", b"INFOabc"), fmt(), chunk(b"junk", b"x"), chunk(b"data", pcm(5, -7))])
        self.assertEqual(self.check(data)[:3], ["ok", "2", "7"])

    def test_a_data_size_past_the_end_is_cut_at_the_end(self):
        data = riff([fmt(), chunk(b"data", pcm(1, 2, 3), size=0xFFFFFFFF)])
        self.assertEqual(self.check(data)[:2], ["ok", "3"])

    def test_a_half_sample_at_the_end_is_dropped(self):
        data = riff([fmt(), chunk(b"data", pcm(1, 2) + b"\x07")])
        self.assertEqual(self.check(data)[:2], ["ok", "2"])

    def test_what_is_not_16_bit_mono_pcm_at_the_rate_is_refused(self):
        samples = chunk(b"data", pcm(1, 2, 3, 4))
        for label, header in {
            "other rate": fmt(rate=44100),
            "stereo": fmt(channels=2),
            "8 bits": fmt(bits=8),
            "float": fmt(tag=3),
        }.items():
            with self.subTest(label):
                self.assertEqual(self.check(riff([header, samples])), ["fail"])
        self.assertEqual(self.check(riff([fmt(rate=44100), samples]), rate=44100)[0], "ok")

    def test_broken_files_are_refused_without_reading_past_the_end(self):
        good = riff([fmt(), chunk(b"data", pcm(1, 2, 3, 4))])
        cases = {
            "empty": b"",
            "not riff": b"x" * 60,
            "no wave tag": b"RIFF\x04\0\0\0AVI ",
            "no fmt before data": riff([chunk(b"data", pcm(1, 2))]),
            "no data": riff([fmt()]),
            "no samples": riff([fmt(), chunk(b"data", b"")]),
            "chunk longer than the file": riff([chunk(b"LIST", b"abcd", size=1000), fmt(), chunk(b"data", pcm(1))]),
            "fmt too short": riff([chunk(b"fmt ", b"\x01\0\x01\0"), chunk(b"data", pcm(1))]),
        }
        for length in range(len(good)):
            cases[f"cut after {length} bytes"] = good[:length]
        answers = self.check_many(cases.values())
        for (label, data), answer in zip(cases.items(), answers):
            with self.subTest(label):
                # the samples start at byte 44: a cut inside them keeps what is left, a cut before them fails
                keeps_samples = label.startswith("cut after") and len(data) >= 46
                self.assertEqual(answer[0], "ok" if keeps_samples else "fail")


if __name__ == "__main__":
    unittest.main()
