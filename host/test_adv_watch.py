import unittest

from adv_watch import Tracker


class TrackerTest(unittest.TestCase):
    def test_windows_and_interval(self):
        tracker = Tracker(gap=5)
        # A scan misses the advertising stick at 4.5 (one miss is not a gap); 18 is 6 s after 12.
        samples = [(0, False), (1.5, True), (3, True), (4.5, False), (6, True), (12, True), (13.5, False),
                   (18, False), (61.5, True), (70, True), (76, False)]
        events = [(t, e) for t, h in samples if (e := tracker.update(t, h))]
        self.assertEqual(events, [
            (1.5, "heard"),
            (18, "gone, heard for 10.5 s (+/- 1.5 s)"),
            (61.5, "heard, 60 s after the last window began"),
            (76, "gone, heard for 8.5 s (+/- 1.5 s)"),
        ])

    def test_never_heard(self):
        tracker = Tracker(gap=5)
        self.assertIsNone(tracker.update(0, False))
        self.assertIsNone(tracker.update(10, False))


if __name__ == "__main__":
    unittest.main()
