"""Tests for stick.py: the pure parts (port pick, otadata, app image length); nothing here touches a stick."""

import contextlib
import io
import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

import stick

MERGED = Path.home() / "backups/sticks3/voicestick-firmware-sticks3-merged-0.6.4.bin"


def record(seq, state=0xFFFFFFFF, crc=None):
    crc = zlib.crc32(struct.pack("<I", seq), 0xFFFFFFFF) if crc is None else crc
    return struct.pack("<I20sII", seq, b"\xff" * 20, state, crc).ljust(0x1000, b"\xff")


ERASED = b"\xff" * 0x1000


class PickPort(unittest.TestCase):
    def test_one_match_is_the_port(self):
        # list_ports pads each device to 20 columns.
        self.assertEqual(stick.pick_port("/dev/cu.usbmodem14101\n"), "/dev/cu.usbmodem14101")
        self.assertEqual(stick.pick_port("/dev/cu.usbmodem1    \n"), "/dev/cu.usbmodem1")

    def test_no_match_asks_for_download_mode(self):
        with self.assertRaises(SystemExit) as caught:
            stick.pick_port("")
        self.assertIn("download mode", str(caught.exception.code))

    def test_several_matches_ask_for_a_port(self):
        with self.assertRaises(SystemExit) as caught:
            stick.pick_port("/dev/cu.usbmodem14101\n/dev/cu.usbmodem14201\n")
        self.assertIn("--port", str(caught.exception.code))
        self.assertIn("/dev/cu.usbmodem14201", str(caught.exception.code))


class BootingSlot(unittest.TestCase):
    def test_record_read_from_the_real_stick(self):
        # First 32 bytes of the StickS3's otadata, read 2026-12-06 (seq 1, state VALID, crc 0x4743989a).
        real = bytes.fromhex("01000000" + "ff" * 20 + "02000000" + "9a984347")
        self.assertEqual(stick.booting_slot(real.ljust(0x1000, b"\xff") + ERASED), (0, 1))

    def test_erased_otadata_boots_slot_0(self):
        self.assertEqual(stick.booting_slot(ERASED * 2), (0, None))

    def test_sequence_picks_the_slot(self):
        self.assertEqual(stick.booting_slot(record(1) + ERASED), (0, 1))
        self.assertEqual(stick.booting_slot(record(2) + ERASED), (1, 2))
        self.assertEqual(stick.booting_slot(record(3) + ERASED), (0, 3))

    def test_highest_valid_record_wins_in_either_sector(self):
        self.assertEqual(stick.booting_slot(record(2) + record(3)), (0, 3))
        self.assertEqual(stick.booting_slot(record(4) + record(3)), (1, 4))

    def test_record_with_a_bad_crc_is_ignored(self):
        self.assertEqual(stick.booting_slot(record(2, crc=0) + record(1)), (0, 1))

    def test_garbage_is_not_guessed(self):
        with self.assertRaises(ValueError):
            stick.booting_slot(b"\x00" * 0x2000)

    def test_an_invalid_state_is_not_guessed(self):
        with self.assertRaises(ValueError):
            stick.booting_slot(record(2, state=3) + ERASED)


class AppLength(unittest.TestCase):
    @unittest.skipUnless(MERGED.exists(), "the saved 0.6.4 image is not on this Mac")
    def test_stock_app_in_the_saved_image(self):
        app = MERGED.read_bytes()[0x10000:]
        self.assertEqual(stick.app_length(app), 0x1625A0)  # also the size of our own stock build


PORT = "/dev/cu.usbmodemTEST"
IMAGE = b"\x00" * 32  # an app image of 0 segments, no appended digest: app_length() says 32


class FakeStick:
    """Stands in for `subprocess.run`: answers the esptool runs stick.py makes and records them.

    `slot_content` is what read-flash returns for the app slot; `fail_on` makes the run whose
    esptool command is that word (`write-flash`, ...) raise like a failed esptool."""

    def __init__(self, slot_content=IMAGE, fail_on=None):
        self.slot_content = slot_content
        self.fail_on = fail_on
        self.runs = []  # one (command word, after mode) per esptool run

    def __call__(self, cmd, **_):
        after, word = cmd[cmd.index("--after") + 1:][:2]
        self.runs.append((word, after))
        if word == self.fail_on:
            raise subprocess.CalledProcessError(2, cmd)
        if word == "read-flash":
            out, offset = Path(cmd[-1]), int(cmd[-3], 16)
            out.write_bytes(record(1).ljust(0x2000, b"\xff") if offset == stick.PARTS["otadata"][0]
                            else self.slot_content)
        return subprocess.CompletedProcess(cmd, 0, stdout=f"MAC: {stick.MAC}\n", stderr="")


class LeavingDownloadMode(unittest.TestCase):
    def run_stick(self, *argv, fake=None):
        fake = fake or FakeStick()
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / "app.bin"
            image.write_bytes(IMAGE)
            with mock.patch.object(stick.subprocess, "run", fake), contextlib.redirect_stdout(io.StringIO()) as out:
                try:
                    code = stick.main(["--port", PORT, *argv, *(["--bin", str(image)] if argv[0] != "reset" else [])])
                except subprocess.CalledProcessError:
                    code = "esptool failed"
        return code, fake.runs, out.getvalue()

    def test_a_matching_flash_ends_with_the_watchdog_reset(self):
        code, runs, out = self.run_stick("flash")
        self.assertEqual(code, 0)
        self.assertEqual(runs, [("read-mac", "no-reset"), ("read-flash", "no-reset"), ("write-flash", "no-reset"),
                                ("read-flash", "no-reset"), ("read-mac", "watchdog-reset")])
        self.assertIn("MATCH", out)
        self.assertNotIn("now power-cycle", out)

    def test_the_watchdog_reset_is_its_own_run_after_the_write(self):
        _, runs, _ = self.run_stick("flash")
        self.assertEqual([after for word, after in runs if word == "write-flash"], ["no-reset"])
        self.assertEqual(runs[-1], ("read-mac", "watchdog-reset"))

    def test_no_reset_leaves_the_stick_in_download_mode(self):
        code, runs, out = self.run_stick("flash", "--no-reset")
        self.assertEqual(code, 0)
        self.assertNotIn("watchdog-reset", [after for _, after in runs])
        self.assertIn("download mode", out)

    def test_a_different_read_back_is_not_reset(self):
        code, runs, out = self.run_stick("flash", fake=FakeStick(slot_content=b"\x01" * 32))
        self.assertEqual(code, 1)
        self.assertNotIn("watchdog-reset", [after for _, after in runs])
        self.assertIn("DIFFERENT", out)

    def test_a_failed_write_is_not_reset(self):
        code, runs, _ = self.run_stick("flash", fake=FakeStick(fail_on="write-flash"))
        self.assertEqual(code, "esptool failed")
        self.assertNotIn("watchdog-reset", [after for _, after in runs])

    def test_verify_alone_does_not_reset(self):
        code, runs, _ = self.run_stick("verify")
        self.assertEqual(code, 0)
        self.assertNotIn("watchdog-reset", [after for _, after in runs])
        self.assertNotIn("write-flash", [word for word, _ in runs])

    def test_the_reset_command_resets_once_a_stick_answers(self):
        code, runs, _ = self.run_stick("reset")
        self.assertEqual(code, 0)
        self.assertEqual(runs, [("read-mac", "no-reset"), ("read-mac", "watchdog-reset")])


if __name__ == "__main__":
    unittest.main()
