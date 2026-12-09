"""Tests for fw.py: only the docker command it assembles; nothing here starts Docker."""

import io
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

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


class BuildDirPerTree(unittest.TestCase):
    """Two trees mounted at the same /app/voicestick must not share a build/ (stale-object bug, 2026-12-08)."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        root = Path(self._tmp.name).resolve()  # main() resolves --tree, and /var is /private/var on macOS
        self.state = root / "state"
        self.main = root / "main"
        self.clone = root / "clone-warm3"
        self.other = root / "other" / "clone-warm3"  # same name, other place
        for tree in (self.main, self.clone, self.other):
            tree.mkdir(parents=True)

    def test_the_first_tree_claims_build_and_keeps_it(self):
        self.assertEqual(fw.build_dir(self.main, self.state, claim=True), self.state / "build")
        self.assertEqual((self.state / "build.tree").read_text().strip(), str(self.main))
        self.assertEqual(fw.build_dir(self.main, self.state), self.state / "build")

    def test_a_dry_look_claims_nothing(self):
        self.assertEqual(fw.build_dir(self.main, self.state), self.state / "build")
        self.assertFalse((self.state / "build.tree").exists())

    def test_another_tree_gets_a_build_of_its_own(self):
        fw.build_dir(self.main, self.state, claim=True)
        clone = fw.build_dir(self.clone, self.state, claim=True)
        self.assertNotEqual(clone, self.state / "build")
        self.assertTrue(clone.name.startswith("build-clone-warm3-"))
        self.assertEqual(fw.build_dir(self.main, self.state), self.state / "build")  # the owner is unchanged
        self.assertEqual(fw.build_dir(self.clone, self.state), clone)  # and the clone's is stable

    def test_trees_with_the_same_folder_name_do_not_share(self):
        fw.build_dir(self.main, self.state, claim=True)
        self.assertNotEqual(fw.build_dir(self.clone, self.state), fw.build_dir(self.other, self.state))

    def test_a_tree_takes_build_over_when_its_owner_is_gone(self):
        fw.build_dir(self.main, self.state, claim=True)
        self.main.rmdir()
        self.assertEqual(fw.build_dir(self.clone, self.state, claim=True), self.state / "build")
        self.assertEqual((self.state / "build.tree").read_text().strip(), str(self.clone))

    def test_docker_mounts_the_tree_and_its_build_at_the_same_guest_paths(self):
        cmd = fw.docker_command(["idf.py", "build"], tree=self.clone, build=self.state / "build-x")
        mounts = [cmd[i + 1] for i, a in enumerate(cmd) if a == "-v"]
        self.assertIn(f"{self.clone}:{fw.APP}", mounts)
        self.assertIn(f"{self.state / 'build-x'}:{fw.APP}/firmware/build", mounts)

    def test_tree_option_builds_that_tree_in_its_own_build_dir(self):
        fw.build_dir(self.main, self.state, claim=True)
        with mock.patch.object(fw, "STATE", self.state):
            text = dry_run("--tree", str(self.clone), "build")
        build = fw.build_dir(self.clone, self.state)
        self.assertIn(f"{self.clone}:{fw.APP} ", text)
        self.assertIn(f"{build}:{fw.APP}/firmware/build", text)

    def test_the_default_tree_keeps_build(self):
        with mock.patch.object(fw, "STATE", self.state):
            fw.build_dir(self.main, self.state, claim=True)
            text = dry_run("--tree", str(self.main), "build")
        self.assertIn(f"{self.state / 'build'}:{fw.APP}/firmware/build", text)


if __name__ == "__main__":
    unittest.main()
