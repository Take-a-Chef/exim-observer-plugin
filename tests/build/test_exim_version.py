"""Check the compiler's version floor independently of the pinned source trees."""

from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]


class EximVersionTests(unittest.TestCase):
    def test_minimum_version(self):
        for version in (410001, 410002, 410003):
            with self.subTest(version=version):
                result = subprocess.run(
                    [
                        "cc",
                        "-E",
                        f"-DOBSERVER_EXIM_VERSION={version}",
                        "src/compat/compat.h",
                    ],
                    cwd=ROOT,
                    text=True,
                    capture_output=True,
                    timeout=10,
                )
                if version < 410002:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("Exim 4.100.2 or newer", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
