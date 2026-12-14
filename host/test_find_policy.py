"""Runs the firmware's own find-my-stick decisions (main/find_policy.h): when the screen stays dark, how long to sleep."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAIN = ROOT / "firmware" / "main"
S = 1_000_000  # one second in microseconds


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class FindPolicyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "find_policy_check"
        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", f"-I{MAIN}",
             str(Path(__file__).with_name("find_policy_check.c")), "-o", str(cls.exe)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def ask(self, *lines):
        run = subprocess.run([str(self.exe)], input="\n".join(lines) + "\n", capture_output=True, text=True)
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        return run.stdout.split()

    def test_screen_is_dark_below_the_limit(self):
        self.assertEqual(self.ask("screen 1 29 30", "screen 1 0 30", "screen 1 5 30"), ["dark"] * 3)

    def test_screen_is_lit_at_or_above_the_limit(self):
        self.assertEqual(self.ask("screen 1 30 30", "screen 1 31 30", "screen 1 100 30"), ["lit"] * 3)

    def test_screen_is_dark_when_the_battery_cannot_be_read(self):
        self.assertEqual(self.ask("screen 0 100 30", "screen 0 0 30"), ["dark"] * 2)

    def test_limit_zero_never_darkens_a_known_battery(self):
        self.assertEqual(self.ask("screen 1 0 0"), ["lit"])

    def test_sleep_is_what_is_left_of_the_period(self):
        # woke, called at 1 s, stayed up 11 s: 30 - 10 = 20 s left
        self.assertEqual(self.ask(f"sleep {11 * S} {1 * S} {30 * S} {5 * S}"), [str(20 * S)])

    def test_sleep_right_after_a_call_is_the_whole_period(self):
        self.assertEqual(self.ask(f"sleep {7 * S} {7 * S} {30 * S} {5 * S}"), [str(30 * S)])

    def test_sleep_is_never_under_the_minimum(self):
        # 28 s since the last call leaves 2 s: raised to 5 s
        self.assertEqual(self.ask(f"sleep {29 * S} {1 * S} {30 * S} {5 * S}"), [str(5 * S)])

    def test_sleep_after_a_late_call_is_the_minimum(self):
        # more than a period since the last call (a long connection): sleep the minimum, not a whole period
        self.assertEqual(self.ask(f"sleep {90 * S} {1 * S} {30 * S} {5 * S}", f"sleep {31 * S} {1 * S} {30 * S} {5 * S}"),
                         [str(5 * S)] * 2)

    def test_sleep_with_a_clock_that_went_back_is_the_minimum(self):
        self.assertEqual(self.ask(f"sleep {1 * S} {50 * S} {30 * S} {5 * S}"), [str(5 * S)])

    def test_sleep_never_exceeds_the_period(self):
        self.assertEqual(self.ask(f"sleep {1 * S} {50 * S} {3 * S} {5 * S}"), [str(3 * S)])


if __name__ == "__main__":
    unittest.main()
