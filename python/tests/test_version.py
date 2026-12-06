"""One version everywhere: the CMake project, the Python package and the
newest CHANGELOG entry."""

import pathlib
import re
import unittest

import lobclient

ROOT = pathlib.Path(__file__).resolve().parents[2]


class VersionTest(unittest.TestCase):
    def test_versions_agree(self):
        cmake = re.search(r"project\(LimitOrderBook VERSION (\S+)", (ROOT / "CMakeLists.txt").read_text()).group(1)
        pyproject = re.search(r'^version = "(.+)"', (ROOT / "python" / "pyproject.toml").read_text(), re.MULTILINE).group(1)
        changelog = re.search(r"^## \[(\d[^\]]*)\]", (ROOT / "CHANGELOG.md").read_text(), re.MULTILINE).group(1)
        self.assertEqual({"cmake": cmake, "pyproject": pyproject, "lobclient": lobclient.__version__,
                          "changelog": changelog}, dict.fromkeys(["cmake", "pyproject", "lobclient", "changelog"], cmake))


if __name__ == "__main__":
    unittest.main()
