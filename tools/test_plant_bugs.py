"""Tests of tools/plant_bugs.py, which plants bugs and tells whether the tests catch them.

Run from the repo root: python -I -B tools/test_plant_bugs.py (docs/architecture/bug-planting.md)
"""

import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import plant_bugs  # noqa: E402

BUGS = """# a comment
file: src/a.cpp
tests: testAdds

== wrong sign
expect: testAdds sees a difference, not a sum
--- old
    return a + b;
--- new
    return a - b;

== another file
file: src/b.cpp
tests: testOne testTwo
expect: nothing is left
--- old
x
--- new
"""


class Parsing(unittest.TestCase):
    def test_a_bug_takes_the_files_defaults_or_its_own(self):
        first, second = plant_bugs.parse_bugs(BUGS)
        self.assertEqual((first.name, first.file, first.tests), ("wrong sign", "src/a.cpp", ("testAdds",)))
        self.assertEqual((first.expect, second.expect), ("testAdds sees a difference, not a sum", "nothing is left"))
        self.assertEqual((first.old, first.new), ("    return a + b;\n", "    return a - b;\n"))
        self.assertEqual((second.file, second.tests), ("src/b.cpp", ("testOne", "testTwo")))
        self.assertEqual((second.old, second.new), ("x\n", ""))

    def test_what_is_missing_or_unknown_is_refused(self):
        code = "--- old\nx\n--- new\ny\n"
        for text in ["", "colour: red\n", code, "file: src/a.cpp\n== no tests\nexpect: x\n" + code,
                     "tests: testA\n== no file\nexpect: x\n" + code,
                     "file: src/a.cpp\ntests: testA\n== no old\nexpect: x\n--- new\nx\n",
                     "file: src/a.cpp\ntests: testA\n== no new\nexpect: x\n--- old\nx\n",
                     "file: src/a.cpp\ntests: testA\n== no expect\n" + code,
                     "file: src/a.cpp\ntests: testA\nexpect: one for all\n== it\nexpect: x\n" + code]:
            with self.subTest(text=text), self.assertRaises(plant_bugs.PlantError):
                plant_bugs.parse_bugs(text)

    # Only C++ in src/ is swapped into tests.exe, and only tools/ is copied for a Python test.
    def test_files_it_cannot_swap_are_refused(self):
        for file, tests in [("assets/shaders/fog.glsl", "testFog"), ("tests/a_test.cpp", "testA"), ("CMakeLists.txt", "testA"),
                            ("src/render/a.glsl", "testA"), ("src/../tests/a.h", "testA"), ("src/a.cpp", "tools/test_run.py"),
                            ("tools/run.py", "testA"), ("tools/../src/a.cpp", "tools/test_run.py")]:
            text = f"file: {file}\ntests: {tests}\n== it\nexpect: x\n--- old\nx\n--- new\ny\n"
            with self.subTest(file=file), self.assertRaises(plant_bugs.PlantError):
                plant_bugs.parse_bugs(text)


class Swapping(unittest.TestCase):
    def test_whole_lines_found_once_are_swapped(self):
        self.assertEqual(plant_bugs.planted(b"a\nb\nc\n", "b\n", "x\n"), b"a\nx\nc\n")
        self.assertEqual(plant_bugs.planted(b"b\nc", "b\n", ""), b"c")

    def test_windows_line_endings_are_kept(self):
        self.assertEqual(plant_bugs.planted(b"a\r\nb\r\nc\r\n", "b\n", "x\ny\n"), b"a\r\nx\r\ny\r\nc\r\n")

    def test_text_found_never_twice_or_inside_a_line_is_refused(self):
        for text in [b"a\n", b"b\nb\n", b"ab\n", b"bc\n"]:
            with self.subTest(text=text), self.assertRaises(plant_bugs.PlantError):
                plant_bugs.planted(text, "b\n", "x\n")


class Verdicts(unittest.TestCase):
    CAUGHT = "Assertion failed: near(a, b), file tests/mat4_test.cpp, line 27\n"

    # Only the test's own assert is a catch: the engine's, an exception or a broken pointer is a crash.
    def test_cpp(self):
        for code, output, word in [(0, "Those tests passed!", "MISSED"), (3, self.CAUGHT, "CAUGHT"),
                                   (3, self.CAUGHT.replace("/", "\\"), "CAUGHT"),
                                   (3, "Assertion failed: i < n, file src/core/a.h, line 2\n", "CRASHED"),
                                   (3, "terminate called after throwing\n", "CRASHED"), (3221225477, "", "CRASHED"),
                                   (0, self.CAUGHT, "MISSED"), (None, self.CAUGHT, "TIMED OUT")]:
            self.assertEqual(plant_bugs.verdict(code, output, python=False)[0], word, (code, output))
        self.assertIn("near(a, b)", plant_bugs.verdict(3, self.CAUGHT, python=False)[1])

    def test_python(self):
        failed, error = "FAIL: test_one (__main__.T.test_one)\n", "ERROR: test_two (__main__.T.test_two)\n"
        for code, output, word in [(0, "OK", "MISSED"), (1, failed, "CAUGHT"), (1, error + failed, "CAUGHT"),
                                   (1, error, "CRASHED"), (1, "SyntaxError: invalid syntax", "CRASHED"), (None, "", "TIMED OUT")]:
            self.assertEqual(plant_bugs.verdict(code, output, python=True)[0], word, (code, output))


# What the branch's `git diff` adds: one test new, beside one kept, one removed and one only declared.
DIFF = """+++ b/tests/list_test.cpp
 void testOld() {
-void testRemoved() {
+void testNew() {
+void testDeclared();
+    void testNested() {
"""


class AddedTests(unittest.TestCase):
    def test_new_tests_are_found(self):
        self.assertEqual(plant_bugs.added_tests(DIFF), ["testNew"])

    # One no bug runs would make a bug only it catches look missed.
    def test_an_added_test_no_bug_runs_is_refused(self):
        bugs = plant_bugs.parse_bugs(BUGS)
        plant_bugs.check_added_tests_run(bugs, ["testAdds", "testTwo"])
        with self.assertRaisesRegex(plant_bugs.PlantError, "testNew"):
            plant_bugs.check_added_tests_run(bugs, ["testNew"])

    def test_python_bugs_alone_need_no_cpp_test(self):
        text = "file: tools/run.py\ntests: tools/test_run.py\n== it\nexpect: x\n--- old\nx\n--- new\ny\n"
        try:
            plant_bugs.check_added_tests_run(plant_bugs.parse_bugs(text), ["testNew"])
        except plant_bugs.PlantError as error:
            self.fail(error)


class PythonCommands(unittest.TestCase):
    # Words after a test file are the classes or tests to run in it.
    def test_words_follow_their_file(self):
        self.assertEqual(plant_bugs.python_tests(("tools/test_a.py", "One", "Two.test_x", "tools/test_b.py")),
                         [["tools/test_a.py", "One", "Two.test_x"], ["tools/test_b.py"]])


class SmallRepo(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()

    def write(self, path, text):
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(text.encode("utf-8"))


class BranchTests(SmallRepo):
    # Committed, changed and not yet given to git; but not the GPU tests, nor the slow ones, which no name runs.
    def test_the_branchs_routine_tests_are_found(self):
        def git(*words):
            subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.com", *words], cwd=self.root,
                           check=True, capture_output=True)
        git("init", "-q", "-b", "main")
        self.write("tests/a_test.cpp", "void testOld() {\n}\n")
        self.write("tests/test_main.cpp", "")
        git("add", "-A")
        git("commit", "-q", "-m", "start")
        git("checkout", "-q", "-b", "feature")
        self.write("tests/b_test.cpp", "void testCommitted() {\n}\nvoid testSlow() {\n}\n")
        git("add", "-A")
        git("commit", "-q", "-m", "more")
        self.write("tests/a_test.cpp", "void testOld() {\n}\nvoid testChanged() {\n}\n")
        self.write("tests/c_test.cpp", "void testNewFile() {\n}\n")
        self.write("tests/gpu/d.cpp", "void testGpu() {\n}\n")
        names = ["testOld", "testCommitted", "testChanged", "testNewFile"]
        self.write("tests/test_main.cpp", 'slowTests{\n{"testSlow", testSlow},\n};\nroutineTests{\n'
                   + "".join(f'{{"{name}", {name}}},\n' for name in names) + "};\n")
        self.assertEqual(sorted(plant_bugs.tests_added_on_branch(self.root)), ["testChanged", "testCommitted", "testNewFile"])


# Runs bugs given as text in a repo, its exit code and output given back.
def run_bugs(root, text, **options):
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        code = plant_bugs.run(root, plant_bugs.parse_bugs(text), **options)
    return code, output.getvalue()


# Every file of a repo but what builds and Python leave, with its bytes, to see that none changed.
def sources(root):
    return {path: path.read_bytes() for path in root.rglob("*")
            if path.is_file() and not {"build", "__pycache__"} & set(path.parts)}


# The real runner on Python tests.
class PythonBugs(SmallRepo):
    HEAD = "file: tools/tool.py\ntests: tools/test_tool.py\n"
    TEST = """import sys, tempfile, unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import tool
class T(unittest.TestCase):
    def test_one(self):
        left = Path(tempfile.gettempdir()) / "left-behind"
        self.assertFalse(left.exists())
        left.write_text("x")
        self.assertEqual(tool.one(), 1)
class Blind(unittest.TestCase):
    def test_nothing(self):
        tool.one()
unittest.main()
"""

    def setUp(self):
        super().setUp()
        self.write("tools/tool.py", "import time\nfrom pathlib import Path\ndef one():\n    return 1\n")
        self.write("tools/test_tool.py", self.TEST)

    def bug(self, name, new, more=""):
        return f"== {name}\nexpect: one() is wrong\n{more}--- old\n    return 1\n--- new\n    {new}\n"

    # Each verdict told, no file changed, and a file a test leaves in the temp folder met by no other bug's test.
    def test_each_bug_is_judged_in_its_own_copy(self):
        before = sources(self.root)
        code, output = run_bugs(self.root, self.HEAD + self.bug("two", "return 2") + self.bug("none", "return None")
                                + self.bug("thrown", "raise ValueError") + self.bug("same", "return 1 + 0"))
        self.assertEqual(code, 1, output)
        for line in ["CAUGHT: two", "CAUGHT: none", "CRASHED: thrown", "MISSED: same", "2 of 4 caught"]:
            self.assertIn(line, output)
        self.assertIn("expected: one() is wrong", output)
        self.assertEqual(sources(self.root), before)

    def test_all_caught_is_success(self):
        code, output = run_bugs(self.root, self.HEAD + self.bug("two", "return 2"))
        self.assertEqual(code, 0, output)
        self.assertIn("1 of 1 caught", output)

    def test_only_the_tests_named_run(self):
        code, output = run_bugs(self.root, self.HEAD + self.bug("two", "return 2", "tests: tools/test_tool.py Blind\n"))
        self.assertEqual(code, 1)
        self.assertIn("MISSED: two", output)

    # With the programs it started, or they would go on unseen: the one it starts here tells its number, then sleeps.
    def test_a_hung_test_is_stopped(self):
        number = self.root / "number"
        sleeper = f"import os, time; open(r'{number}', 'w').write(str(os.getpid())); time.sleep(40)"
        hang = f"import subprocess, sys; subprocess.run([sys.executable, '-c', {sleeper!r}])"
        code, output = run_bugs(self.root, self.HEAD + self.bug("hangs", hang), least_seconds=2)
        self.assertEqual(code, 1)
        self.assertIn("TIMED OUT: hangs", output)
        running = subprocess.run(["tasklist", "/NH", "/FI", f"PID eq {number.read_text()}"], capture_output=True, text=True)
        self.assertNotIn("python", running.stdout)

    # What a killed run left goes after a day; a run going on now keeps its folder.
    def test_old_folders_are_removed(self):
        old, new = (self.root / (plant_bugs.WORK_PREFIX + name) for name in ("old", "new"))
        for folder in (old, new):
            folder.mkdir()
        os.utime(old, (time.time() - 2 * plant_bugs.OLD_SECONDS,) * 2)
        with mock.patch("tempfile.gettempdir", return_value=str(self.root)):
            plant_bugs.remove_old_work()
        self.assertEqual((old.exists(), new.exists()), (False, True))

    def test_tests_failing_without_a_bug_stop_the_run(self):
        for text, shown in [(self.HEAD.replace("test_tool.py", "test_tool.py Typo"), "Typo"),
                            (self.HEAD.replace("test_tool.py", "test_gone.py"), "test_gone.py")]:
            code, output = run_bugs(self.root, text + self.bug("two", "return 2"))
            self.assertEqual(code, 1)
            self.assertIn("without a bug", output)
            self.assertIn(shown, output)
            self.assertNotIn("CAUGHT", output)

    def test_text_not_found_stops_before_any_test(self):
        with self.assertRaisesRegex(plant_bugs.PlantError, "'it'"):
            run_bugs(self.root, self.HEAD + "== it\nexpect: x\n--- old\nnot there\n--- new\n")

    # Each bug's test waits until the other's has started, so they only end when both run at once.
    def test_bugs_run_side_by_side(self):
        meeting = (self.root / "meeting").as_posix()
        Path(meeting).mkdir()

        def wait(mine, other):
            return (f"Path('{meeting}/{mine}').write_text('')\n"
                    f"    while not Path('{meeting}/{other}').exists(): time.sleep(0.01)\n    return 2")
        code, output = run_bugs(self.root, self.HEAD + self.bug("a", wait("a", "b")) + self.bug("b", wait("b", "a")),
                                least_seconds=20)
        self.assertEqual(code, 0, output)

    # The progress window's lines: a count that ends whole.
    def test_progress_is_told(self):
        _, output = run_bugs(self.root, self.HEAD + self.bug("two", "return 2") + self.bug("three", "return 3"))
        told = [json.loads(line.removeprefix("##progress ")) for line in output.splitlines() if line.startswith("##progress ")]
        self.assertEqual([(line["done"], line["total"]) for line in told], [(0, 3), (1, 3), (2, 3), (3, 3)])


# The real compiler and linker on a tiny program: two sources, a header both read, a library, and a test.
@unittest.skipUnless((plant_bugs.MSYS2 / "ucrt64/bin/g++.exe").exists(), "no compiler")
class CppBugs(SmallRepo):
    HEAD = "tests: testOne\n"
    CMAKE = """cmake_minimum_required(VERSION 3.28)
project(Small LANGUAGES CXX)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/build")
add_compile_options("-fmacro-prefix-map=${CMAKE_SOURCE_DIR}/=")
add_link_options("-Wl,--stack,3145728")
include_directories("${CMAKE_SOURCE_DIR}/src")
add_library(engine OBJECT src/math/a.cpp src/math/b.cpp)
add_executable(tests EXCLUDE_FROM_ALL tests/main.cpp)
add_executable(gputests EXCLUDE_FROM_ALL tests/gpu/main.cpp)
target_link_libraries(tests PRIVATE engine ws2_32)
target_link_libraries(gputests PRIVATE engine)
"""
    MAIN = """#include "math/one.h"
#include <winsock2.h>
#include <cassert>
#include <cstring>
int main(int count, char** words) {
    if (count != 3 || std::strcmp(words[2], "testOne")) return 1;
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    assert(high - low == 3145728);
    WSADATA data;
    WSAStartup(0x202, &data);
    assert(a() == b());
    assert(one() == 1 && a() == 1);
}
"""

    def setUp(self):
        super().setUp()
        self.make_program()

    def make_program(self):
        self.write("CMakeLists.txt", self.CMAKE)
        shutil.copy(Path(__file__).resolve().parent.parent / "CMakePresets.json", self.root)
        self.write("src/math/one.h", "#pragma once\r\ninline int one() {\r\n    return 1;\r\n}\r\nint a();\r\nint b();\r\n")
        self.write("src/math/a.cpp", '#include "math/one.h"\r\nint a() {\r\n    return one();\r\n}\r\n')
        self.write("src/math/b.cpp", '#include "math/one.h"\r\nint b() {\r\n    return one();\r\n}\r\n')
        self.write("tests/main.cpp", self.MAIN)
        self.write("tests/gpu/main.cpp", "int main() {}\n")
        environment = plant_bugs.build_environment()
        done = subprocess.run([shutil.which("cmake", path=environment["PATH"]), "--preset", "mewton"], cwd=self.root,
                              env=environment, capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)

    def bug(self, name, file, old, new):
        return f"== {name}\nfile: {file}\nexpect: not 1\n--- old\n{old}\n--- new\n{new}\n"

    # A bug in one source, in a header (every file reading it must get it, or a() and b() disagree), one that doesn't
    # compile, one that breaks the program and one that changes nothing; no source changes. The one that changes nothing
    # would be caught by the stack's size if the program were not linked with the project's own options.
    def test_sources_and_headers(self):
        before = sources(self.root)
        code, output = run_bugs(self.root, self.HEAD
                                + self.bug("source", "src/math/b.cpp", "    return one();", "    return one() + 1;")
                                + self.bug("header", "src/math/one.h", "    return 1;", "    return 2;")
                                + self.bug("broken", "src/math/a.cpp", "    return one();", "    return two();")
                                + self.bug("crash", "src/math/a.cpp", "    return one();", "    __builtin_trap();")
                                + self.bug("nothing", "src/math/a.cpp", "    return one();", "    return one() * 1;"))
        self.assertEqual(code, 1, output)
        for line in ["CAUGHT: source", "CAUGHT: header", "BUILD FAILED: broken", "CRASHED: crash", "MISSED: nothing",
                     "2 of 5 caught", "a() == b()", "one() == 1 && a() == 1", "'two' was not declared"]:
            self.assertIn(line, output)
        self.assertEqual(sources(self.root), before)

    # A header read past the include folders, as from the same folder, would be the real one: told, not called missed.
    def test_a_header_read_from_its_own_folder_is_told(self):
        self.write("src/math/b.cpp", '#include "one.h"\nint b() {\n    return one();\n}\n')
        code, output = run_bugs(self.root, self.HEAD + self.bug("header", "src/math/one.h", "    return 1;", "    return 2;"))
        self.assertEqual(code, 1)
        self.assertIn("BUILD FAILED: header", output)
        self.assertIn("reads the real", output)

    # Also when the repo's folder ends as the bug's folder is named (0): the suite failed when a temp folder did.
    def test_a_repo_named_like_a_bugs_folder_is_told_apart(self):
        self.root = self.root / "repo0"
        self.make_program()
        self.test_a_header_read_from_its_own_folder_is_told()

    def test_a_file_the_tests_do_not_hold_is_refused(self):
        self.write("src/math/unused.h", "int unused();\n")
        with self.assertRaisesRegex(plant_bugs.PlantError, "unused.h"):
            run_bugs(self.root, self.HEAD + self.bug("unused", "src/math/unused.h", "int unused();", "int used();"))

    def test_a_failing_build_is_told(self):
        self.write("src/math/a.cpp", "int a() { return nothing; }\n")
        code, output = run_bugs(self.root, self.HEAD + self.bug("b", "src/math/b.cpp", "    return one();", "    return 2;"))
        self.assertEqual(code, 1)
        self.assertIn("without a bug", output)
        self.assertIn("'nothing' was not declared", output)


if __name__ == "__main__":
    unittest.main(verbosity=1)
