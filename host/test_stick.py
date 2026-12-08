"""Tests for stick.py: the pure parts (port pick, otadata, app image length); nothing here touches a stick."""

import struct
import unittest
import zlib
from pathlib import Path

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


if __name__ == "__main__":
    unittest.main()
