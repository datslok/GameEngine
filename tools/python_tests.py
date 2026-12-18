"""Runs every Python test under tools/, telling its progress a test at a time (docs/architecture/progress-window.md).

Run from the repo root, in the window: python -I tools/run.py --name "Python tests" -- python -I -B tools/python_tests.py
Tests are found, not listed: every test_*.py. Exit code 1 when one fails or a file cannot be loaded.
"""

import importlib.util
import json
import sys
import traceback
import unittest
from pathlib import Path


def tell(**message):
    print("##progress " + json.dumps(message), flush=True)


# A test's name as the window shows it: file, class and method.
def step_name(test):
    return f"{type(test).__module__} {type(test).__name__}.{test._testMethodName}"


# Every single test of a suite, its suites opened.
def tests_in(suite):
    for test in suite:
        if isinstance(test, unittest.TestSuite):
            yield from tests_in(test)
        else:
            yield test


class ToldResult(unittest.TextTestResult):
    def startTest(self, test):
        tell(start=step_name(test))
        super().startTest(test)

    def stopTest(self, test):
        super().stopTest(test)
        failed = len(self.failures) + len(self.errors)
        if failed:
            tell(note=f"{failed} failed")


# The tests of every file under the folder, by path, and whether every file could be loaded.
def load(folder):
    tests, loaded = [], True
    for path in sorted(folder.rglob("test_*.py")):
        try:
            spec = importlib.util.spec_from_file_location(path.stem, path)
            module = importlib.util.module_from_spec(spec)
            sys.modules[path.stem] = module
            spec.loader.exec_module(module)
            tests += tests_in(unittest.defaultTestLoader.loadTestsFromModule(module))
        except Exception:
            print(f"{path} could not be loaded:\n{traceback.format_exc()}", flush=True)
            loaded = False
    return tests, loaded


def main():
    folder = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent
    tests, loaded = load(folder)
    tell(steps=[step_name(test) for test in tests])
    result = unittest.TextTestRunner(stream=sys.stdout, resultclass=ToldResult, verbosity=0).run(unittest.TestSuite(tests))
    return 0 if loaded and result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
