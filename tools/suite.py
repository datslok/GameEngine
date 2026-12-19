"""Chooses what the suite runs, says why, and runs it: the docs check alone when a branch changed only docs, else the
build, the C++ tests and the Python tests (docs/architecture/test-lanes.md).

Called by tools/visible_tests.ps1, the command to type. Each job is a row in the progress window.
    python -I -B tools/suite.py [--build release|debug] [--lanes N] [--arguments=--times]
"""

import argparse
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from programs import build_environment  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
MAIN_BRANCH = "main"
GIT_SECONDS = 30
MOST_FILES_NAMED = 3

# Each build's folder.
BUILDS = {"release": "build/release", "debug": "build"}


# What git prints, or None when it fails.
def git_output(root, *arguments):
    try:
        done = subprocess.run(["git", *arguments], cwd=root, capture_output=True, encoding="utf-8", errors="replace",
                              timeout=GIT_SECONDS)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return done.stdout if done.returncode == 0 else None


# Why a branch needs the whole suite, or None when it changed only docs, which no test reads. Anything unclear needs
# it: a needless run costs a minute, a wrongly skipped one lets a bug through.
def why_whole(root):
    unclear = "git could not tell what changed"
    branch = git_output(root, "branch", "--show-current")
    if branch is None:
        return unclear
    if branch.strip() in ("", MAIN_BRANCH):
        return "on main" if branch.strip() else "on no branch"
    # Where the branch left main: compared with main as it is now, others' work would count as the branch's.
    start = git_output(root, "merge-base", "HEAD", MAIN_BRANCH)
    if start is None:
        return unclear
    # A renamed file counts under both names, as code renamed to a doc is code removed.
    changed = git_output(root, "diff", "--name-only", "--no-renames", "-z", start.strip())
    new = git_output(root, "ls-files", "--others", "--exclude-standard", "-z")
    if changed is None or new is None:
        return unclear
    paths = {path for path in (changed + new).split("\0") if path}
    if not paths:
        return "nothing changed since main"
    others = sorted(path for path in paths if not path.endswith(".md"))
    if not others:
        return None
    more = f" and {len(others) - MOST_FILES_NAMED} more" if len(others) > MOST_FILES_NAMED else ""
    return f"changed: {', '.join(others[:MOST_FILES_NAMED])}{more}"


# One job: its row's name, its command, and whether a failure ends the suite.
@dataclass(frozen=True)
class Job:
    name: str
    command: list
    needed: bool = False


# A Python tool's job.
def tool_job(name, tool, *arguments):
    return Job(name, [sys.executable, "-I", "-B", f"tools/{tool}", *arguments])


# What to say and the jobs to run. Asked for by name, the debug build or the tests' own arguments run whatever changed.
def choose(root, build, lanes, arguments):
    program = f"{BUILDS[build]}/tests.exe"
    lane_words = ["--lanes", str(lanes)] if lanes > 0 else []
    build_job = Job(f"Build tests ({build})", ["make", f"BUILD={build}", "tests"], needed=True)
    if arguments:
        return "As asked", [build_job, Job(f"Tests ({build}, one by one)", [str(root / program), *arguments])]
    cpp_jobs = [build_job, tool_job(f"Tests ({build})", "cpp_tests.py", program, *lane_words)]
    if build == "debug":
        return "The C++ tests alone, as the Python tests are the same in both builds", cpp_jobs
    why = why_whole(root)
    if why is None:
        return "The docs check alone: only docs changed", [tool_job("Docs check", "docs_check.py")]
    return f"The whole suite: {why}", [*cpp_jobs, tool_job("Python tests", "python_tests.py", *lane_words)]


# Runs each job through the starter and returns the first failure's exit code, or 0. The others still run after a
# failed test, so one run shows every failure, and the last line names them: the first may be far up.
def run_jobs(root, jobs):
    environment = build_environment()
    failed, code = [], 0
    for job in jobs:
        result = subprocess.run([sys.executable, "-I", "tools/run.py", "--name", job.name, "--", *job.command], cwd=root,
                                env=environment).returncode
        if result != 0:
            failed.append(job.name)
            code = code or result
            if job.needed:
                break
    print(f"Failed: {', '.join(failed)}" if failed else f"Passed: {', '.join(job.name for job in jobs)}", flush=True)
    return code


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--build", choices=BUILDS, default="release")
    parser.add_argument("--lanes", type=int, default=0, help="how many tests run at once (0: a lane a core)")
    parser.add_argument("--arguments", default="", help="for tests.exe, in one word: --arguments=\"--only testA\"")
    options = parser.parse_args()
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    told, jobs = choose(ROOT, options.build, options.lanes, options.arguments.split())
    print(f"{told}.", flush=True)
    return run_jobs(ROOT, jobs)


if __name__ == "__main__":
    sys.exit(main())
