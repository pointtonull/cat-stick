"""Tests for fw.py: only the docker command it assembles; nothing here starts Docker."""

import io
import unittest
from contextlib import redirect_stdout

import fw


def dry_run(*argv):
    out = io.StringIO()
    with redirect_stdout(out):
        assert fw.main(["--dry-run", *argv]) == 0
    return out.getvalue()


class DockerCommand(unittest.TestCase):
    def test_build_runs_idf_for_the_stick_in_the_pinned_image(self):
        text = dry_run("build")
        self.assertIn("espressif/idf:release-v6.1", text)
        self.assertIn("IDF_TARGET=esp32s3", text)
        self.assertTrue(text.rstrip().endswith("idf.py -DBOARD=m5stack_stick_s3 build"))

    def test_heavy_dirs_come_from_outside_the_synced_tree(self):
        cmd = fw.docker_command(["idf.py", "build"])
        mounts = [cmd[i + 1] for i, a in enumerate(cmd) if a == "-v"]
        self.assertEqual(len(mounts), 3)
        for host_dir in ("build", "managed_components"):
            host = next(m for m in mounts if m.endswith(f"/firmware/{host_dir}"))
            self.assertIn(".local/share/voicestick/fw/", host)

    def test_idf_passes_arguments_through(self):
        self.assertTrue(dry_run("idf", "size", "--format", "raw").rstrip().endswith("idf.py size --format raw"))

    def test_idf_accepts_a_leading_option(self):
        self.assertTrue(dry_run("idf", "--version").rstrip().endswith("idf.py --version"))

    def test_no_tty_flags_when_not_asked(self):
        cmd = fw.docker_command(["idf.py", "build"])
        self.assertNotIn("-t", cmd)
        self.assertNotIn("-i", cmd)


if __name__ == "__main__":
    unittest.main()
