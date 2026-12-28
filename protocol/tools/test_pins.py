import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(__file__).with_name("pin-siblings.py")
ENV = {
    **os.environ, "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_SYSTEM": os.devnull,
    "GIT_AUTHOR_NAME": "test", "GIT_AUTHOR_EMAIL": "test@example.test",
    "GIT_COMMITTER_NAME": "test", "GIT_COMMITTER_EMAIL": "test@example.test",
    "GIT_COMMITTER_DATE": "2026-01-02T03:04:05+0200",
}


class PinTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.sibling = Path(temporary.name) / "dep"
        self.root = Path(temporary.name) / "user"
        for path in (self.sibling, self.root):
            path.mkdir()
            self.git(path, "init", "-q")
        self.old = self.commit(self.sibling, "one")
        (self.root / "dep.lock.json").write_text(
            json.dumps({"repository": "https://example.test/x/dep", "revision": self.old})
        )
        (self.root / "go.mod").write_text("require example.test/x/dep v0.0.0-1-old\n")
        for name in ("link.md", "CHANGELOG.md"):
            (self.root / name).write_text(self.old)
        self.commit(self.root, "user")

    def git(self, path, *args):
        return subprocess.check_output(["git", "-C", path, *args], text=True, env=ENV).strip()

    def commit(self, path, text):
        (path / "file").write_text(text)
        self.git(path, "add", "-A")
        self.git(path, "commit", "-qm", text)
        return self.git(path, "rev-parse", "HEAD")

    def pin(self, *args):
        return subprocess.run(
            [sys.executable, TOOL, *args], cwd=self.root, env=ENV, capture_output=True, text=True, check=False
        ).returncode

    def test_update(self):
        new = self.commit(self.sibling, "two")
        self.assertEqual(self.pin("--check"), 1)
        self.assertIn(self.old, (self.root / "link.md").read_text())
        self.assertEqual(self.pin(), 0)
        self.assertEqual(json.loads((self.root / "dep.lock.json").read_text())["revision"], new)
        self.assertEqual((self.root / "link.md").read_text(), new)
        self.assertEqual((self.root / "CHANGELOG.md").read_text(), self.old)
        self.assertEqual(
            (self.root / "go.mod").read_text(),
            f"require example.test/x/dep v0.0.0-20260102010405-{new[:12]}\n",
        )
        self.assertEqual(self.pin("--check"), 0)

    def test_remote_pins_use_pushed_commit(self):
        checker = TOOL.with_name("check-remote-pins.py")
        self.git(self.sibling, "branch", "-M", "main")
        remote = self.root.parent / "published"
        self.git(self.sibling, "clone", "--bare", ".", str(remote))
        self.git(self.sibling, "remote", "add", "origin", str(remote))
        old_tip = self.git(self.root, "rev-parse", "HEAD")
        new = self.commit(self.sibling, "local only")
        self.assertEqual(self.pin(), 0)
        self.commit(self.root, "new pin")

        def check(tip):
            return subprocess.run(
                [sys.executable, checker, "origin", "test"], cwd=self.root, env=ENV,
                input=f"refs/heads/main {tip} refs/heads/main {old_tip}\n",
                capture_output=True, text=True, check=False,
            )

        self.assertEqual(check(old_tip).returncode, 0)
        self.assertEqual(check("0" * 40).returncode, 0)
        blocked = check(self.git(self.root, "rev-parse", "HEAD"))
        self.assertNotEqual(blocked.returncode, 0)
        self.assertIn(new, blocked.stderr)
        self.git(remote, "fetch", str(self.sibling), "main:refs/heads/main")
        self.assertEqual(check(old_tip).returncode, 0)
        self.assertEqual(check(self.git(self.root, "rev-parse", "HEAD")).returncode, 0)

    def test_reject_unreviewed(self):
        (self.sibling / "file").write_text("dirty")
        self.assertNotEqual(self.pin(), 0)
        self.git(self.sibling, "checkout", "-q", "--orphan", "other")
        self.commit(self.sibling, "unrelated")
        self.assertNotEqual(self.pin(), 0)
        self.assertIn(self.old, (self.root / "dep.lock.json").read_text())


if __name__ == "__main__":
    unittest.main()
