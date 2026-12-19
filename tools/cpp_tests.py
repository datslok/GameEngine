"""Runs the routine C++ tests side by side, each in a process of its own (docs/architecture/test-lanes.md).

Run from the repo root, whose assets the tests read; tools/visible_tests.ps1 builds them first:
    python -I tools/run.py --name "Tests (release)" -- python -I -B tools/cpp_tests.py build/release/tests.exe [--lanes N]
"""

import argparse
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from lanes import run_in_lanes  # noqa: E402
from programs import Programs, build_environment, own_temp  # noqa: E402

# Six on 16 threads. Measured there: 4 lanes 24 s, 6 23 s, 8 26 s, 16 27 s, as testForest alone keeps five cores busy.
LANES = max(1, (os.cpu_count() or 1) * 3 // 8)


# Starts each test anew: a failed assert ends its whole process.
class CppLane:
    def __init__(self, program, programs, folder):
        self.program, self.programs = program, programs
        self.environment = {**build_environment(), **own_temp(folder)}

    def run(self, name, seconds):
        return self.programs.run([*self.program, "--only", name], Path.cwd(), self.environment, seconds)

    def close(self):
        pass


# program: the words that start the test program.
def run(program, lanes=LANES):
    programs = Programs()
    code, output = programs.run([*program, "--list"], Path.cwd(), build_environment())
    if code != 0:
        print(f"The test program could not list its tests, exit code {code}:\n{output}")
        return 1
    return run_in_lanes(output.split(), lanes, lambda folder: CppLane(program, programs, folder))


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("program", type=Path, help="tests.exe")
    parser.add_argument("--lanes", type=int, default=LANES, help="how many tests run at once")
    options = parser.parse_args()
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    return run([str(options.program.resolve())], options.lanes)


if __name__ == "__main__":
    sys.exit(main())
