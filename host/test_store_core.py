"""Builds the firmware's store_core.c for the host and runs its C tests (ADR-005).

The C test file is firmware/components/store/host_test/test_store_core.c;
this only compiles it with the host compiler, strict warnings on, and runs it in
a scratch directory. Skipped when the fork is not checked out or no `cc` exists.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

STORE = Path(__file__).resolve().parent.parent / "firmware" / "components" / "store"
FLAGS = ["-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Wextra", "-Werror", "-O1", "-g"]


@unittest.skipUnless((STORE / "store_core.c").exists(), "firmware fork not checked out")
@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class StoreCore(unittest.TestCase):
    def test_c_tests_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test_store_core"
            scratch = Path(tmp) / "store"
            scratch.mkdir()
            build = subprocess.run(
                ["cc", *FLAGS, "-I", str(STORE / "include"),
                 str(STORE / "store_core.c"), str(STORE / "host_test" / "test_store_core.c"),
                 "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            # A relative dir: paths stay far below STORE_PATH_MAX whatever the temp dir is.
            run = subprocess.run([str(exe), scratch.name], cwd=tmp, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("all tests passed", run.stdout)


if __name__ == "__main__":
    unittest.main()
