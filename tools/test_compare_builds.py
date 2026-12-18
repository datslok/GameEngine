"""Tests of tools/compare_builds.py. Run from the repo root: python -I tools/test_compare_builds.py"""

import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import compare_builds  # noqa: E402

ROOT = "E:/r"
MAKE = ("mkdir -p build/obj/src\n"
        "g++ -Isrc -Iexternal -DA -std=c++23 -Wall -Wextra -g -O0 -DDEBUG_BUILD -Wno-x -MMD -MP -c src/a.cpp -o build/obj/src/a.o\n"
        "gcc -std=c99 -Wall -g -O2 -MMD -MP -c external/v.c -o build/obj/external/v.o\n"
        "g++ -std=c++23 -g build/obj/src/a.o -o build/game.exe -lSDL3\n"
        "glslc -Isrc -MD -MF x.d assets/shaders/a.comp -o assets/shaders/a.comp.spv\n")


# CMake's record of one compile, as it writes it: full paths, its own define, the folders' backslashes.
def entry(source, flags, compiler="g++", config="Debug"):
    file = "E:/r/" + source
    output = f"CMakeFiles\\engine.dir\\{config}\\{source}.obj".replace("/", "\\")
    command = (f'C:\\msys64\\ucrt64\\bin\\{compiler}.exe -DCMAKE_INTDIR=\\"{config}\\" {flags} '
               f'-fmacro-prefix-map=E:/r/= -o {output} -c {file}')
    return {"directory": "E:/r/build/cmake", "command": command, "file": file, "output": output}


GOOD_A = "-DA -DDEBUG_BUILD -IE:/r/src -IE:/r/external -O0 -g -std=c++23 -Wall -Wextra -Wno-x"
GOOD_V = "-O0 -g -std=c99 -Wall -O2"


class Compare(unittest.TestCase):
    def differences(self, *entries, make=MAKE, config="Debug"):
        return compare_builds.differences(compare_builds.make_compiles(make, ROOT),
                                          compare_builds.cmake_compiles(json.dumps(entries), config, ROOT))

    # Only compiles are read, not links or shaders, each with its object.
    def test_makes_compiles(self):
        compiles = compare_builds.make_compiles(MAKE, ROOT)
        self.assertEqual(sorted(compiles), ["external/v.c", "src/a.cpp"])
        self.assertEqual(compiles["src/a.cpp"].object, "build/obj/src/a.o")

    # The same flags in CMake's order and with full paths are the same compile; the last -O wins.
    def test_the_same_flags_pass(self):
        self.assertEqual(self.differences(entry("src/a.cpp", GOOD_A), entry("external/v.c", GOOD_V, "gcc")), [])

    # The other configuration's compiles are left out.
    def test_only_the_configuration_asked_for(self):
        other = entry("src/b.cpp", GOOD_A, config="Release")
        self.assertEqual(self.differences(entry("src/a.cpp", GOOD_A), entry("external/v.c", GOOD_V, "gcc"), other), [])

    # Whatever changes the program or its warnings is told, with the file's name.
    def test_each_difference_is_told(self):
        for what, changed in [("lost define", GOOD_A.replace("-DA ", "")), ("new define", GOOD_A + " -DNEW"),
                              ("optimisation", GOOD_A + " -O2"), ("standard", GOOD_A.replace("c++23", "gnu++23")),
                              ("folders' order", GOOD_A.replace("-IE:/r/src -IE:/r/external", "-IE:/r/external -IE:/r/src")),
                              ("warning undone", GOOD_A.replace("-Wextra -Wno-x", "-Wno-x -Wextra")),
                              ("no symbols", GOOD_A.replace(" -g", "")), ("new flag", GOOD_A + " -ffp-contract=off")]:
            found = self.differences(entry("src/a.cpp", changed), entry("external/v.c", GOOD_V, "gcc"))
            self.assertEqual(len(found), 1, what)
            self.assertIn("src/a.cpp", found[0])
        found = self.differences(entry("src/a.cpp", GOOD_A, "gcc"), entry("external/v.c", GOOD_V, "gcc"))
        self.assertEqual(len(found), 1, "compiler")

    # A file only one of them builds is told, and a file CMake compiles twice.
    def test_missing_extra_and_double(self):
        a, v = entry("src/a.cpp", GOOD_A), entry("external/v.c", GOOD_V, "gcc")
        self.assertEqual(self.differences(a), ["external/v.c: only make compiles it"])
        self.assertEqual(self.differences(a, v, entry("src/b.cpp", GOOD_A)), ["src/b.cpp: only CMake compiles it"])
        with self.assertRaises(ValueError):
            self.differences(a, v, a)

    # Comparing nothing would look like success.
    def test_nothing_to_compare_fails(self):
        with self.assertRaises(ValueError):
            self.differences(make="")
        with self.assertRaises(ValueError):
            self.differences()


if __name__ == "__main__":
    unittest.main()
