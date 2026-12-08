"""Tests for store_dump.py: the message parser against hand-made bytes, against files written by the
firmware's own store_core.c (host cc), and through a real LittleFS image (littlefs-python via uvx)."""

import io
import shutil
import subprocess
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

import store_dump

STORE = Path(__file__).resolve().parent.parent / "firmware" / "components" / "store"


def make_message(mid=7, stream_id=3, seqs=(10, 11, 13), trailer=(0, 0, None), started=1000):
    data = store_dump.HEADER.pack(b"VSM1", 1, 32, 0, mid, stream_id, 1, 1, 16000, 60, 0, started, 0)
    for i, seq in enumerate(seqs):
        payload = bytes([i + 1]) * (100 + i)
        data += store_dump.RECORD.pack(len(payload), seq) + payload
    if trailer is not None:
        flags, gesture, frames = trailer
        data += store_dump.TRAILER.pack(0, 8, flags, gesture, 0, len(seqs) if frames is None else frames)
    return data


class ParseMessage(unittest.TestCase):
    def test_committed_message(self):
        msg = store_dump.parse_message("00000007.vsm", make_message(trailer=(0x2, 0, None)))
        self.assertEqual((msg.id, msg.stream_id, msg.sample_rate, msg.frame_ms, msg.started_ms),
                         (7, 3, 16000, 60, 1000))
        self.assertEqual(msg.seqs, [10, 11, 13])
        self.assertEqual([len(p) for p in msg.payloads], [100, 101, 102])
        self.assertEqual(msg.trailer, (0x2, 0, 3))
        self.assertEqual(msg.flag_names(), "full")
        self.assertEqual(msg.gaps(), 1)
        self.assertEqual(msg.tail, 0)

    def test_cut_record_and_no_trailer(self):
        data = make_message(trailer=None) + store_dump.RECORD.pack(150, 14) + b"\xab" * 40
        msg = store_dump.parse_message("00000007.tmp", data)
        self.assertEqual(len(msg.payloads), 3)
        self.assertIsNone(msg.trailer)
        self.assertEqual(msg.flag_names(), "no-trailer")
        self.assertEqual(msg.tail, 44)

    def test_foreign_file_is_refused(self):
        with self.assertRaises(ValueError):
            store_dump.parse_message("x.vsm", b"VSM2" + bytes(28))
        with self.assertRaises(ValueError):
            store_dump.parse_message("x.vsm", b"VSM1")

    def test_sequence_wraps_at_16_bits(self):
        msg = store_dump.parse_message("a.vsm", make_message(seqs=(0xFFFE, 0xFFFF, 0, 1)))
        self.assertEqual(msg.gaps(), 0)
        self.assertEqual(msg.seq32(), [0xFFFE, 0xFFFF, 0x10000, 0x10001])


class CaptureLines(unittest.TestCase):
    def test_frames_between_start_and_end_markers(self):
        import json
        msg = store_dump.parse_message("a.vsm", make_message(seqs=(10, 11, 13), started=5000))
        frames = [bytes.fromhex(json.loads(line)["hex"]) for line in store_dump.capture_lines(msg)]
        heads = [store_dump.AUDIO.unpack_from(f) for f in frames]
        # version, type, header_len, stream_id, flags, _, seq, ts, payload_len
        self.assertEqual([h[4] for h in heads], [1, 0, 0, 0, 2])
        self.assertEqual([h[6] for h in heads], [9, 10, 11, 13, 14])
        self.assertEqual([h[7] for h in heads], [5000, 5000, 5060, 5120, 5180])
        self.assertEqual([h[8] for h in heads], [0, 100, 101, 102, 0])
        self.assertEqual(frames[1][18:], msg.payloads[0])
        self.assertTrue(all(h[:4] == (2, 1, 18, 3) for h in heads))


# Writes messages with the firmware's own code: two committed, one cut by its budget, one left open.
C_DRIVER = r"""
#include <stdio.h>
#include <string.h>
#include "store_core.h"
int main(int argc, char **argv) {
    const char *dir = argv[1];
    uint8_t frame[150];
    for (uint32_t id = 1; id <= 4; ++id) {
        store_header_t h = {.id = id, .stream_id = (uint16_t)(40 + id), .codec = STORE_CODEC_OPUS,
                            .channels = 1, .sample_rate = 16000, .frame_ms = 60, .started_ms = 1000 * id};
        store_writer_t w;
        uint64_t budget = id == 3 ? 32 + 3 * 154 + 12 : 1 << 20;
        if (store_writer_open(&w, dir, &h, budget, 4) != STORE_OK) return 10 + (int)id;
        for (uint16_t i = 0; i < 5 * id; ++i) {
            memset(frame, (int)(id * 16 + i), sizeof(frame));
            store_result_t r = store_writer_append(&w, (uint16_t)(100 * id + i), frame, sizeof(frame));
            if (r != STORE_OK && !(id == 3 && r == STORE_FULL)) return 20 + (int)id;
        }
        if (id == 4) return 0; /* left open, as after a reset */
        if (store_writer_commit(&w) != STORE_OK) return 30 + (int)id;
    }
    return 1;
}
"""


@unittest.skipUnless((STORE / "store_core.c").exists(), "firmware fork not checked out")
@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class FirmwareWriter(unittest.TestCase):
    def test_reads_what_store_core_writes(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "driver.c").write_text(C_DRIVER)
            build = subprocess.run(
                ["cc", "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Werror", "-I", str(STORE / "include"),
                 str(STORE / "store_core.c"), str(tmp / "driver.c"), "-o", str(tmp / "driver")],
                capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            (tmp / "store").mkdir()
            run = subprocess.run([str(tmp / "driver"), "store"], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            names = sorted(p.name for p in (tmp / "store").iterdir())
            self.assertEqual(names, ["00000001.vsm", "00000002.vsm", "00000003.vsm", "00000004.tmp"])
            msgs = {p.name: store_dump.parse_message(p.name, p.read_bytes()) for p in (tmp / "store").iterdir()}
            one = msgs["00000001.vsm"]
            self.assertEqual((one.id, one.stream_id, one.started_ms, one.trailer), (1, 41, 1000, (0, 0, 5)))
            self.assertEqual(one.seqs, [100, 101, 102, 103, 104])
            self.assertEqual(one.payloads[2], bytes([18]) * 150)
            self.assertEqual(len(msgs["00000002.vsm"].payloads), 10)
            full = msgs["00000003.vsm"]
            self.assertEqual((len(full.payloads), full.flag_names(), full.trailer[2]), (3, "full", 3))
            # The open one was fsynced every 4 frames; the host keeps all 20, with no trailer.
            open_ = msgs["00000004.tmp"]
            self.assertEqual((len(open_.payloads), open_.trailer, open_.tail), (20, None, 0))
            self.assertTrue(all(m.tail == 0 for m in msgs.values()))


@unittest.skipUnless(shutil.which("uvx"), "no uvx for littlefs-python")
class LittleFsImage(unittest.TestCase):
    def test_lists_and_captures_messages_from_an_image(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            src = tmp / "src"
            src.mkdir()
            (src / "00000001.vsm").write_bytes(make_message(mid=1, trailer=(0, 0, None)))
            (src / "00000002.tmp").write_bytes(make_message(mid=2, trailer=None))
            image = tmp / "storage.bin"
            subprocess.run(["uvx", "--quiet", "--from", "littlefs-python", "littlefs-python", "create",
                            "--block-size", "4096", "--block-count", "16", "--name-max", "64",
                            str(src), str(image)], check=True, capture_output=True)
            out = io.StringIO()
            with redirect_stdout(out):
                code = store_dump.main(["capture", str(image), str(tmp / "caps")])
            self.assertEqual(code, 0, out.getvalue())
            self.assertIn("00000001.vsm: id=1 stream=3 frames=3 audio=0.18s flags=- gaps=1", out.getvalue())
            self.assertIn("00000002.tmp: id=2", out.getvalue())
            self.assertIn("2 message files, 0 unreadable, 0 other files", out.getvalue())
            self.assertEqual(len((tmp / "caps" / "00000001.jsonl").read_text().splitlines()), 5)


if __name__ == "__main__":
    unittest.main()
