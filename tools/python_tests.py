"""Runs every Python test under tools/, side by side (docs/architecture/test-lanes.md).

Run from the repo root, in the window:
    python -I tools/run.py --name "Python tests" -- python -I -B tools/python_tests.py [--lanes N]
Tests are found, not listed: every test_*.py. Exit code 1 when one fails or a file cannot be loaded.
"""

import argparse
import contextlib
import importlib.util
import os
import subprocess
import sys
import threading
import traceback
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from lanes import run_in_lanes  # noqa: E402
from programs import as_text, own_temp, plain_environment, stop  # noqa: E402

# One a core. Measured on 8 cores: 4 lanes 15 s, 8 9 s, 16 8 s, with single tests twice as slow.
LANES = max(1, (os.cpu_count() or 1) // 2)


# Every single test of a suite, its suites opened.
def tests_in(suite):
    for test in suite:
        if isinstance(test, unittest.TestSuite):
            yield from tests_in(test)
        else:
            yield test


# The tests of every file under the folder, by path, each under its name (file, class and method), and whether every
# file could be loaded.
def load(folder):
    tests, loaded = {}, True
    for path in sorted(folder.rglob("test_*.py")):
        try:
            spec = importlib.util.spec_from_file_location(path.stem, path)
            module = importlib.util.module_from_spec(spec)
            sys.modules[path.stem] = module
            spec.loader.exec_module(module)
            for test in tests_in(unittest.defaultTestLoader.loadTestsFromModule(module)):
                tests[f"{path.stem} {type(test).__name__}.{test._testMethodName}"] = test
        except Exception:
            print(f"{path} could not be loaded:\n{traceback.format_exc()}", flush=True)
            loaded = False
    return tests, loaded


# The worker: runs each test it is told the name of, and answers "passed" or "failed". Its questions and answers get
# handles of their own; what the tests and their programs print goes to the lane's file, and they read nothing.
def work(folder):
    questions = os.fdopen(os.dup(0), encoding="utf-8")
    answers = os.fdopen(os.dup(1), "w", encoding="utf-8")
    nothing = os.open(os.devnull, os.O_RDONLY)
    os.dup2(nothing, 0)
    os.dup2(2, 1)
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    tests, _ = load(folder)
    for question in questions:
        result = unittest.TestResult()
        unittest.TestSuite([tests[question.strip()]]).run(result)
        for _, why in result.failures + result.errors:
            print(why)
        sys.stdout.flush()
        answers.write("passed\n" if result.wasSuccessful() else "failed\n")
        answers.flush()


# One worker, kept for test after test, since loading the files takes longer than most tests. One that ended or was
# stopped is replaced at the next test.
class PythonLane:
    def __init__(self, tests_folder, folder):
        self.command = [sys.executable, "-I", "-B", str(Path(__file__).resolve()), str(tests_folder), "--worker"]
        self.environment = {**plain_environment(), **own_temp(folder)}
        self.output = folder / "output.txt"
        self.worker = None

    def run(self, name, seconds):
        if self.worker is None:
            with open(self.output, "wb") as output:
                self.worker = subprocess.Popen(self.command, env=self.environment, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                               stderr=output, encoding="utf-8")
        worker, before, stopped = self.worker, self.output.stat().st_size, threading.Event()

        def stop_worker():
            stopped.set()
            stop(worker)

        timer = threading.Timer(seconds, stop_worker)
        timer.start()
        try:
            # A worker that ended already gives no answer either.
            with contextlib.suppress(OSError):
                worker.stdin.write(name + "\n")
                worker.stdin.flush()
            answer = worker.stdout.readline().strip()
        finally:
            timer.cancel()
        code = {"passed": 0, "failed": 1}.get(answer)
        if code is None:
            timer.join()
            self.close()
            code = None if stopped.is_set() else worker.returncode
        with open(self.output, "rb") as output:
            output.seek(before)
            return code, as_text(output.read())

    def close(self):
        worker, self.worker = self.worker, None
        if worker is not None:
            worker.stdout.close()
            with contextlib.suppress(OSError):  # what an ended worker never read
                worker.stdin.close()
            worker.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("folder", type=Path, nargs="?", default=Path(__file__).resolve().parent)
    parser.add_argument("--lanes", type=int, default=LANES, help="how many tests run at once")
    parser.add_argument("--worker", action="store_true", help=argparse.SUPPRESS)
    options = parser.parse_args()
    if options.worker:
        work(options.folder)
        return 0
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    tests, loaded = load(options.folder)
    code = run_in_lanes(list(tests), options.lanes, lambda folder: PythonLane(options.folder, folder))
    return code if loaded else 1


if __name__ == "__main__":
    sys.exit(main())
