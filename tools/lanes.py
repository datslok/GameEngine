"""Runs tests side by side, the longest first (docs/architecture/test-lanes.md). Used by cpp_tests.py and python_tests.py.

A lane runs one test at a time and takes the next when it is done. Its class, the caller's, has run(name, seconds), which
gives the exit code (None when it took longer) and the output, and close().
"""

import concurrent.futures
import json
import math
import os
import sys
import tempfile
import threading
import time
from pathlib import Path

from programs import time_limit

WORK_PREFIX = "mewton-lanes-"

# How long a test never timed may take.
FIRST_TIME_SECONDS = 600.0

# One a core. Measured on 8 cores and 16 threads: the C++ suite 19 s with 4, 15 with 6, 14 with 8, 13 with 10 to 16; the
# Python tests 15 s with 4, 9 with 8, 8 with 16, with single tests twice as slow.
LANES = max(1, (os.cpu_count() or 1) // 2)

# How much of a failed test's output is shown: its end, where the reason stands.
MOST_CHARACTERS = 4000


# Every test's seconds last run, from the file the starter keeps (tools/run.py); none without it.
def last_times():
    try:
        return json.loads(Path(os.environ["PROGRESS_TIMES"]).read_text(encoding="utf-8"))["steps"]
    except (KeyError, OSError, ValueError):
        return {}


# What is told while the tests run: to the window when the starter started this, else a counted line a test.
class Teller:
    def __init__(self, total):
        self.to_starter = "PROGRESS_LINES" in os.environ
        self.total, self.done = total, 0
        self.guard = threading.Lock()

    # In one piece: the lanes tell at the same time.
    def message(self, **message):
        if self.to_starter:
            self.line("##progress " + json.dumps(message))

    def line(self, text):
        with self.guard:
            sys.stdout.write(text + "\n")
            sys.stdout.flush()

    def finished(self, name, seconds):
        with self.guard:
            self.done += 1
            count = self.done
        if not self.to_starter:
            self.line(f"[{count}/{self.total}] {name}  {seconds:.1f} s")


# Runs every test, failures or not, and returns the exit code. open_lane(folder) gives a lane, whose folder is its own.
def run_in_lanes(names, count, open_lane):
    if not names:
        print("No tests to run")
        return 1
    last = last_times()
    # One never timed may be long, so it goes first.
    waiting = sorted(names, key=lambda name: -last.get(name, math.inf))
    taking = threading.Lock()
    teller = Teller(len(names))
    failures = {}

    def next_test():
        with taking:
            return waiting.pop(0) if waiting else None

    def run_lane(number, folder):
        lane = open_lane(folder)
        try:
            while (name := next_test()) is not None:
                teller.message(start=name, lane=number)
                limit = time_limit(last[name]) if name in last else FIRST_TIME_SECONDS
                started = time.monotonic()
                code, output = lane.run(name, limit)
                teller.finished(name, time.monotonic() - started)
                if code != 0:
                    why = f"TIMED OUT after {limit:.0f} s" if code is None else f"FAILED, exit code {code}"
                    failures[name] = f"{name}: {why}\n{output[-MOST_CHARACTERS:].strip()}"
                    teller.message(note=f"{len(failures)} failed")
            teller.message(end=number)
        finally:
            lane.close()

    teller.message(steps=names)
    with tempfile.TemporaryDirectory(prefix=WORK_PREFIX, ignore_cleanup_errors=True) as work, \
            concurrent.futures.ThreadPoolExecutor(count) as pool:
        running = []
        for number in range(min(count, len(names))):
            folder = Path(work).resolve() / str(number)
            folder.mkdir()
            running.append(pool.submit(run_lane, number, folder))
        for lane in running:
            lane.result()
    failed = [name for name in names if name in failures]
    for name in failed:
        print(f"\n{failures[name]}")
    print(f"\n{len(failed)} of {len(names)} failed: {', '.join(failed)}" if failed else f"All {len(names)} tests passed")
    return 1 if failed else 0
