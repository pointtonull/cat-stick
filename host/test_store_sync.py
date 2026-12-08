import hashlib
import tempfile
import unittest
from pathlib import Path

import store_sync
from store_sync import FLAG_END, FLAG_START, Receiver, StoreFrame, parse_store_frame


def wire(sid, flags, mid, offset, payload, header_len=20):
    """A frame as voice_ble_send_store_data lays it out, byte by byte."""
    head = bytes([2, 0x05, header_len, 0, sid & 0xFF, sid >> 8, flags, 0,
                  *mid.to_bytes(4, "little"), *offset.to_bytes(4, "little"),
                  len(payload) & 0xFF, len(payload) >> 8, 0, 0])
    return head + bytes(header_len - 20) + payload


class ParseTest(unittest.TestCase):
    def test_fields(self):
        f = parse_store_frame(wire(0x0102, FLAG_START, 12345678, 70000, b"abc"))
        self.assertEqual(f, StoreFrame(0x0102, FLAG_START, 12345678, 70000, b"abc"))

    def test_extension_bytes_are_skipped(self):
        self.assertEqual(parse_store_frame(wire(1, 0, 2, 3, b"xy", header_len=24)).payload, b"xy")

    def test_other_frames_are_none(self):
        self.assertIsNone(parse_store_frame(bytes([2, 0x01]) + bytes(20)))
        self.assertIsNone(parse_store_frame(bytes([2, 0x00, 0, 0])))
        self.assertIsNone(parse_store_frame(bytes([1, 0x05]) + bytes(20)))

    def test_truncated(self):
        with self.assertRaises(ValueError):
            parse_store_frame(wire(1, 0, 2, 0, b"abcd")[:-1])
        with self.assertRaises(ValueError):
            parse_store_frame(wire(1, 0, 2, 0, b"")[:19])


def frame(offset, payload, flags=0, mid=7):
    return StoreFrame(1, flags, mid, offset, payload)


class ReceiverTest(unittest.TestCase):
    def test_in_order(self):
        rx = Receiver(7, 6)
        rx.feed(frame(0, b"abc", FLAG_START))
        self.assertFalse(rx.done)
        rx.feed(frame(3, b"def", FLAG_END))
        self.assertTrue(rx.done)
        self.assertEqual((bytes(rx.data), rx.frames, rx.broken), (b"abcdef", 2, None))

    def test_gap_stops_it(self):
        rx = Receiver(7, 9)
        rx.feed(frame(0, b"abc", FLAG_START))
        rx.feed(frame(6, b"ghi", FLAG_END))
        self.assertIn("gap", rx.broken)
        self.assertEqual(rx.offset, 3)
        rx.feed(frame(3, b"def"))  # nothing more is taken once broken
        self.assertEqual(rx.offset, 3)

    def test_end_flag_must_match_the_size(self):
        early = Receiver(7, 6)
        early.feed(frame(0, b"abc", FLAG_START | FLAG_END))
        self.assertFalse(early.done)
        self.assertIn("end flag", early.broken)
        late = Receiver(7, 3)
        late.feed(frame(0, b"abc", FLAG_START))
        self.assertIn("end flag", late.broken)

    def test_other_message_and_overrun(self):
        rx = Receiver(7, 3)
        rx.feed(frame(0, b"abc", FLAG_END, mid=8))
        self.assertIn("message 8", rx.broken)
        rx = Receiver(7, 2)
        rx.feed(frame(0, b"abc", FLAG_END))
        self.assertIn("past", rx.broken)

    def test_resume_and_empty_read_at_the_end(self):
        rx = Receiver(7, 4, bytearray(b"ab"))
        rx.feed(frame(2, b"cd", FLAG_START | FLAG_END))
        self.assertTrue(rx.done)
        rx = Receiver(7, 4, bytearray(b"abcd"))
        rx.feed(frame(4, b"", FLAG_START | FLAG_END))
        self.assertTrue(rx.done)


class SaveTest(unittest.TestCase):
    def test_saved_bytes_and_digest(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "sync" / "00000007.vsm"
            store_sync.save_durably(path, b"VSM1 data")
            self.assertEqual(store_sync.digest_on_disk(path), (9, hashlib.sha256(b"VSM1 data").hexdigest()))
            self.assertEqual([p.name for p in path.parent.iterdir()], ["00000007.vsm"])


if __name__ == "__main__":
    unittest.main()
