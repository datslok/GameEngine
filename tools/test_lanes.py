"""Tests of tools/lanes.py, which runs tests side by side, and of its two users: tools/cpp_tests.py and tools/python_tests.py.

Run from the repo root: python -I -B tools/test_lanes.py (docs/architecture/test-lanes.md)
"""

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))

import cpp_tests  # noqa: E402
import lanes  # noqa: E402
import programs  # noqa: E402
import python_tests  # noqa: E402
import run  # noqa: E402


def messages_in(output):
    return [message for message in map(run.message_in, output.splitlines()) if message]


# A lane that only notes what it was asked; the tests named in `fails` fail, the one called "hung" runs too long.
class NotingLane:
    def __init__(self, folder, noted, fails):
        self.folder, self.noted, self.fails = folder, noted, fails

    def run(self, name, seconds):
        self.noted.append((name, seconds, self.folder))
        if name == "hung":
            return None, "half a line"
        return (3, f"why {name} failed") if name in self.fails else (0, "quiet")

    def close(self):
        self.noted.append(("closed", 0, self.folder))


class Lanes(unittest.TestCase):
    # What the lanes did and printed, with last run's times and under the starter or not.
    def run_lanes(self, names, count, times=None, fails=(), told=True, lane=NotingLane):
        noted, output = [], io.StringIO()
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "times.json"
            if times is not None:
                file.write_text(json.dumps({"total": 1.0, "steps": times}))
            environment = {"PROGRESS_LINES": "1", "PROGRESS_TIMES": str(file)} if told else {}
            with mock.patch.dict(os.environ, environment), contextlib.redirect_stdout(output):
                if not told:
                    for name in programs.STARTERS_VARIABLES:
                        os.environ.pop(name, None)
                code = lanes.run_in_lanes(names, count, lambda lane_folder: lane(lane_folder, noted, fails))
        return code, output.getvalue(), noted

    # Longest first, so that none is left to run alone at the end; one never timed may be long, so it goes before them.
    def test_the_longest_go_first(self):
        _, _, noted = self.run_lanes(["a", "b", "new", "c"], 1, {"a": 1.0, "b": 3.0, "c": 2.0})
        self.assertEqual([name for name, _, _ in noted], ["new", "b", "c", "a", "closed"])

    def test_without_times_the_order_is_kept(self):
        _, _, noted = self.run_lanes(["b", "a", "c"], 1)
        self.assertEqual([name for name, _, _ in noted][:3], ["b", "a", "c"])

    # Both lanes must be inside a test at once for the barrier to open; one after the other, it breaks.
    def test_they_run_side_by_side(self):
        barrier = threading.Barrier(2)

        class Meeting(NotingLane):
            def run(self, name, seconds):
                try:
                    barrier.wait(timeout=10)
                except threading.BrokenBarrierError:
                    return 1, "alone"
                return 0, ""

        self.assertEqual(self.run_lanes(["a", "b"], 2, lane=Meeting)[0], 0)

    # Each lane has a temp folder of its own, gone at the end.
    def test_each_lane_has_a_folder(self):
        class Slow(NotingLane):
            def run(self, name, seconds):
                time.sleep(0.05)
                return super().run(name, seconds)

        _, _, noted = self.run_lanes([str(number) for number in range(6)], 3, lane=Slow)
        folders = {folder for _, _, folder in noted}
        self.assertEqual(len(folders), 3)
        self.assertFalse(any(folder.exists() for folder in folders))

    # A failure stops nothing: every test runs, and the failed ones are told at the end with what they printed.
    def test_every_failure_is_told_at_the_end(self):
        code, output, noted = self.run_lanes(["a", "b", "c", "d"], 1, fails=("a", "c"))
        self.assertEqual(code, 1)
        self.assertEqual([name for name, _, _ in noted], ["a", "b", "c", "d", "closed"])
        for part in ["a: FAILED, exit code 3\nwhy a failed", "c: FAILED, exit code 3\nwhy c failed", "2 of 4 failed: a, c"]:
            self.assertIn(part, output)
        self.assertNotIn("quiet", output)
        self.assertIn({"note": "2 failed"}, messages_in(output))

    def test_all_passed(self):
        code, output, _ = self.run_lanes(["a", "b"], 2)
        self.assertEqual(code, 0)
        self.assertIn("All 2 tests passed", output)

    # Nothing to run is a mistake in what was asked, not a pass.
    def test_no_tests_is_a_failure(self):
        self.assertEqual(self.run_lanes([], 2)[0], 1)

    # A test may take 30 s and five times its last time; one never timed, ten minutes.
    def test_a_hung_test_is_stopped(self):
        code, output, noted = self.run_lanes(["hung", "new"], 1, {"hung": 4.0})
        self.assertEqual({name: seconds for name, seconds, _ in noted if name != "closed"}, {"hung": 50.0, "new": 600.0})
        self.assertEqual(code, 1)
        self.assertIn("hung: TIMED OUT after 50 s\nhalf a line", output)

    # The window is told each test's start in its lane, and when a lane has no more.
    def test_the_window_is_told(self):
        _, output, _ = self.run_lanes(["a", "b"], 1)
        self.assertEqual(messages_in(output), [{"steps": ["a", "b"]}, {"start": "a", "lane": 0}, {"start": "b", "lane": 0}, {"end": 0}])

    # Typed by hand, a counted line a test.
    def test_by_hand_it_counts(self):
        _, output, _ = self.run_lanes(["a", "b"], 1, told=False)
        self.assertEqual(messages_in(output), [])
        self.assertRegex(output, r"\[1/2\] a +0\.0 s\n\[2/2\] b +0\.0 s\n")

    # A lane that breaks is an error of the run, not a test quietly left out.
    def test_a_broken_lane_is_told(self):
        class Broken(NotingLane):
            def run(self, name, seconds):
                raise OSError("no such program")

        with self.assertRaisesRegex(OSError, "no such program"):
            self.run_lanes(["a", "b"], 2, lane=Broken)


# A program that answers --list and --only as tests.exe does.
STAND_IN = """import os, sys, tempfile, time
if sys.argv[1] == "--list":
    print("testGood\\ntestBad\\ntestTemp")
    sys.exit()
assert sys.argv[1] == "--only" and len(sys.argv) == 3
if sys.argv[2] == "testBad":
    print("Assertion failed: x", file=sys.stderr)
    sys.exit(3)
if sys.argv[2] == "testTemp":
    assert "mewton-lanes-" in tempfile.gettempdir() and "PROGRESS_LINES" not in os.environ
"""


class CppTests(unittest.TestCase):
    def run_stand_in(self, text):
        output = io.StringIO()
        with tempfile.TemporaryDirectory() as folder, contextlib.redirect_stdout(output), \
                mock.patch.dict(os.environ, {"PROGRESS_LINES": "1"}):
            file = Path(folder) / "stand_in.py"
            file.write_text(text)
            return cpp_tests.run([sys.executable, "-I", str(file)], 2), output.getvalue()

    # Each listed test runs in a process of its own, with its own temp folder and without the starter's variables.
    def test_each_listed_test_is_run(self):
        code, output = self.run_stand_in(STAND_IN)
        self.assertEqual(code, 1)
        self.assertEqual(messages_in(output)[0], {"steps": ["testGood", "testBad", "testTemp"]})
        self.assertIn("1 of 3 failed: testBad", output)
        self.assertIn("Assertion failed: x", output)

    def test_a_program_that_cannot_list_is_told(self):
        code, output = self.run_stand_in("import sys; print('broken here'); sys.exit(5)")
        self.assertEqual(code, 1)
        self.assertIn("exit code 5:\nbroken here", output)
        self.assertEqual(messages_in(output), [])


# tools/python_tests.py on a folder of sample tests.
class PythonTests(unittest.TestCase):
    def run_on(self, body, *options):
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / "sub").mkdir()
            (Path(folder) / "sub" / "test_one.py").write_text(
                "import os, subprocess, sys, tempfile, time, unittest\nclass One(unittest.TestCase):\n" + body)
            (Path(folder) / "test_two.py").write_text("import unittest\nclass Two(unittest.TestCase):\n    def test_b(self): pass\n")
            return subprocess.run([sys.executable, "-I", "-B", str(TOOLS / "python_tests.py"), folder, *options], capture_output=True,
                                  text=True, timeout=60, env={**programs.plain_environment(), "PROGRESS_LINES": "1"})

    def test_every_test_is_a_step(self):
        ran = self.run_on("    def test_a(self): pass\n")
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        messages = messages_in(ran.stdout)
        self.assertEqual(messages[0], {"steps": ["test_one One.test_a", "test_two Two.test_b"]})
        self.assertEqual(sorted(message["start"] for message in messages if "start" in message), messages[0]["steps"])

    # What a test and the programs it starts print is told with its failure, and is never taken for an answer.
    def test_failures_are_told(self):
        ran = self.run_on("    def test_a(self):\n        print('passed')\n        subprocess.run([sys.executable, '-c', 'print(\"from a child\")'])\n"
                          "        self.fail('broken here')\n    def test_c(self): print('not shown')\n")
        self.assertEqual(ran.returncode, 1)
        for part in ["passed\n", "from a child", "broken here", "1 of 3 failed: test_one One.test_a"]:
            self.assertIn(part, ran.stdout)
        self.assertNotIn("not shown", ran.stdout)

    # Only its own output, not that of the tests its lane ran before.
    def test_a_failure_shows_its_own_output(self):
        ran = self.run_on("    def test_a(self): print('from before')\n    def test_c(self): self.fail('broken here')\n", "--lanes", "1")
        self.assertIn("broken here", ran.stdout)
        self.assertNotIn("from before", ran.stdout)

    # An error in a subtest, or before the test's own code, is a failure too.
    def test_errors_count(self):
        ran = self.run_on("    def test_a(self):\n        with self.subTest(): raise ValueError('inside')\n")
        self.assertEqual(ran.returncode, 1)
        self.assertIn("inside", ran.stdout)

    # A test that ends its process fails, and the lane goes on with a new one.
    def test_a_crash_ends_one_test(self):
        ran = self.run_on("    def test_a(self): os._exit(7)\n    def test_c(self): self.fail('reached')\n", "--lanes", "1")
        self.assertIn("test_one One.test_a: FAILED, exit code 7", ran.stdout)
        self.assertIn("reached", ran.stdout)
        self.assertIn("2 of 3 failed", ran.stdout)

    # One that ended between two tests is told, not waited for.
    def test_a_worker_gone_between_tests(self):
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
            (Path(folder) / "test_one.py").write_text("import unittest\nclass One(unittest.TestCase):\n    def test_a(self): pass\n")
            lane = python_tests.PythonLane(Path(folder), Path(folder))
            self.addCleanup(lane.close)
            self.assertEqual(lane.run("test_one One.test_a", 30.0)[0], 0)
            programs.stop(lane.worker)
            try:
                code = lane.run("test_one One.test_a", 30.0)[0]
            except OSError as error:
                self.fail(f"the lane broke: {error}")
            self.assertNotIn(code, (None, 0))
            self.assertEqual(lane.run("test_one One.test_a", 30.0)[0], 0)
            lane.close()

    # A file that cannot be loaded fails the run instead of being left out.
    def test_a_broken_file_fails(self):
        ran = self.run_on("    this is not python\n")
        self.assertEqual(ran.returncode, 1)
        self.assertIn("test_one", ran.stdout)


# A worker of the Python tests' that runs too long is stopped with what it started, and the next test gets a new one.
class HungWorker(unittest.TestCase):
    def test_a_hung_test_is_stopped(self):
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
            tests, lane_folder = Path(folder) / "tests", Path(folder) / "lane"
            tests.mkdir()
            lane_folder.mkdir()
            (tests / "test_one.py").write_text(
                "import subprocess, sys, unittest\nclass One(unittest.TestCase):\n    def test_a(self):\n"
                "        child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
                "        print('child', child.pid)\n        child.wait()\n    def test_b(self): pass\n")
            lane = python_tests.PythonLane(tests, lane_folder)
            self.addCleanup(lane.close)
            started = time.monotonic()
            code, output = lane.run("test_one One.test_a", 2.0)
            self.assertIsNone(code)
            self.assertLess(time.monotonic() - started, 20.0)
            child = output.split("child ")[1].split()[0]
            listed = subprocess.run(["tasklist", "/FI", f"PID eq {child}"], capture_output=True, text=True).stdout
            self.assertNotIn(child, listed)
            self.assertEqual(lane.run("test_one One.test_b", 30.0)[0], 0)
            lane.close()


if __name__ == "__main__":
    unittest.main(verbosity=1)
