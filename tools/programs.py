"""Starting programs, many at once, for the tools that run tests (tools/lanes.py, tools/plant_bugs.py)."""

import os
import subprocess
import tempfile
import threading
from pathlib import Path

MSYS2 = Path("C:/msys64")

# What the starter (tools/run.py) sets for the command it runs; a program that command starts would tell its own progress.
STARTERS_VARIABLES = ("NINJA_STATUS", "PROGRESS_LINES", "PROGRESS_TIMES")

# A test may take this long and five times what it took before: side by side everything runs slower.
LEAST_SECONDS = 30.0
TIMES_AS_LONG = 5.0


def time_limit(seconds, least=LEAST_SECONDS):
    return least + TIMES_AS_LONG * seconds


def plain_environment():
    return {name: value for name, value in os.environ.items() if name not in STARTERS_VARIABLES}


# Where the compiler and the game's DLLs are: MSYS2 is not on the PC's PATH.
def build_environment():
    folders = [str(MSYS2 / "ucrt64/bin"), str(MSYS2 / "usr/bin"), os.environ["PATH"]]
    return {**plain_environment(), "PATH": os.pathsep.join(folders)}


# A temp folder of a run's own, so tests that use fixed names there don't meet.
def own_temp(folder):
    temp = folder / "temp"
    temp.mkdir(exist_ok=True)
    return {"TEMP": str(temp), "TMP": str(temp)}


# Stops a process with everything it started.
def stop(process):
    subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)
    process.wait()


def as_text(output):
    return output.decode("utf-8", errors="replace").replace("\r\n", "\n")


# Starts programs, never more at once than the PC has threads, however many ask.
class Programs:
    def __init__(self):
        self.slots = threading.Semaphore(os.cpu_count() or 1)

    # A program's exit code (None when it ran too long) and what it wrote. Its output goes to a file: a pipe would stay
    # open, and be waited for, while a program it started still ran.
    def run(self, command, folder, environment, seconds=None):
        with self.slots, tempfile.TemporaryFile() as output:
            process = subprocess.Popen(command, cwd=folder, env=environment, stdin=subprocess.DEVNULL, stdout=output,
                                       stderr=subprocess.STDOUT)
            try:
                code = process.wait(seconds)
            except subprocess.TimeoutExpired:
                stop(process)
                code = None
            output.seek(0)
            return code, as_text(output.read())
