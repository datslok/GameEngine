"""Tests of tools/package_demo.py, which zips the demo for a PC without MSYS2.

Run from the repo root: python -I -B tools/test_package_demo.py (docs/architecture/build.md)
"""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import package_demo  # noqa: E402
from programs import MSYS2, build_environment  # noqa: E402


# A real program, linked by either linker and stripped as the packaging does it. lld writes the time of the link in two
# places, and strip puts its own in the first.
@unittest.skipUnless((MSYS2 / "ucrt64/bin/g++.exe").exists(), "no compiler")
class BuildTime(unittest.TestCase):
    def setUp(self):
        self.folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.folder)

    def tool(self, *command):
        environment = build_environment()
        done = subprocess.run([shutil.which(command[0], path=environment["PATH"]), *command[1:]], cwd=self.folder,
                              env=environment, capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def program(self, linker):
        (self.folder / "main.cpp").write_text("int main() { return 0; }\n", encoding="utf-8")
        self.tool("g++", "-g", f"-fuse-ld={linker}", "main.cpp", "-o", "linked.exe")
        self.tool("strip", "--strip-debug", "-o", "packed.exe", "linked.exe")
        return self.folder / "packed.exe"

    # The time in a program's header.
    def stamp(self, data):
        header = int.from_bytes(data[0x3C:0x40], "little")
        return data[header + 8:header + 12]

    # Both times gone and nothing else changed; link_time_left: whether the stripped program still held the link's.
    def check(self, linker, link_time_left):
        exe = self.program(linker)
        before = exe.read_bytes()
        linked, stripped = self.stamp((self.folder / "linked.exe").read_bytes()), self.stamp(before)
        self.assertNotIn(bytes(4), (linked, stripped))
        if link_time_left:
            self.assertIn(linked, before)
        package_demo.clear_build_time(exe)
        self.assertEqual(exe.read_bytes(), before.replace(linked, bytes(4)).replace(stripped, bytes(4)))
        subprocess.run([str(exe)], env=build_environment(), check=True)

    def test_every_time_is_cleared(self):
        self.check("lld", True)

    def test_a_program_without_the_second(self):
        self.check("bfd", False)

    def test_another_file_is_refused(self):
        other = self.folder / "other.exe"
        other.write_bytes(bytes(200))
        with self.assertRaises(package_demo.PackagingError):
            package_demo.clear_build_time(other)


if __name__ == "__main__":
    unittest.main(verbosity=1)
