"""Runs the firmware's own Wi-Fi decisions (components/wifi_link/include/wifi_policy.h): what a stored network may be
called, and which stored network to join."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = ROOT / "firmware" / "components" / "wifi_link" / "include"


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class WifiPolicyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "wifi_policy_check"
        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", f"-I{INCLUDE}",
             str(Path(__file__).with_name("wifi_policy_check.c")), "-o", str(cls.exe)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def ask(self, *lines):
        run = subprocess.run([str(self.exe)], input="\n".join(lines) + "\n", capture_output=True, text=True)
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        return run.stdout.split()

    def test_a_password_is_empty_or_8_to_63_characters(self):
        self.assertEqual(self.ask("valid home -", "valid home 12345678", f"valid home {'x' * 63}"), ["yes"] * 3)
        self.assertEqual(self.ask("valid home 1234567", f"valid home {'x' * 64}"), ["no"] * 2)

    def test_a_name_is_1_to_32_bytes(self):
        self.assertEqual(self.ask(f"valid {'n' * 32} -", "valid n -"), ["yes"] * 2)
        self.assertEqual(self.ask(f"valid {'n' * 33} -"), ["no"])

    def test_the_strongest_stored_network_in_range_wins(self):
        self.assertEqual(self.ask("pick home phone / phone=-50 home=-70 cafe=-30"), ["1"])
        self.assertEqual(self.ask("pick home phone / phone=-80 home=-60"), ["0"])

    def test_none_in_range_is_minus_one(self):
        self.assertEqual(self.ask("pick home phone / cafe=-30", "pick home phone /", "pick / home=-40"), ["-1"] * 3)

    def test_a_name_shared_by_several_access_points_counts_at_its_best(self):
        self.assertEqual(self.ask("pick home phone / home=-90 phone=-60 home=-40"), ["0"])

    def test_a_tie_goes_to_the_earlier_stored_network(self):
        self.assertEqual(self.ask("pick home phone / phone=-50 home=-50"), ["0"])

    def test_a_longer_name_is_not_a_match(self):
        self.assertEqual(self.ask("pick home / home2=-30 hom=-30"), ["-1"])


if __name__ == "__main__":
    unittest.main()
