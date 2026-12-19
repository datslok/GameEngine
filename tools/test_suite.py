"""Tests of tools/suite.py, which chooses what the suite runs and runs it, and of tools/visible_tests.ps1, which calls it.

Run from the repo root: python -I -B tools/test_suite.py (docs/architecture/test-lanes.md)
"""

import functools
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))

import suite  # noqa: E402

# Stands in for tools/run.py: notes the job it was given, then ends as failures.json says.
STARTER = """import json, os, sys
from pathlib import Path
root = Path(__file__).resolve().parent.parent
name, command = sys.argv[2], sys.argv[4:]
with open(root / "build/jobs.txt", "a", encoding="utf-8") as jobs:
    jobs.write(json.dumps({"name": name, "command": command, "folder": os.getcwd(), "path": os.environ["PATH"]}) + "\\n")
sys.exit(json.loads((root / "build/failures.json").read_text(encoding="utf-8")).get(name, 0))
"""

BUILD, CPP, PYTHON, DOCS = "Build tests (release)", "Tests (release)", "Python tests", "Docs check"


def git(root, *arguments):
    subprocess.run(["git", "-C", str(root), *arguments], check=True, capture_output=True)


def write(root, path, text):
    file = root / path
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_text(text, encoding="utf-8")


# The repo each test starts from, on a branch `feature` off `main`, built once and copied: copying takes far less time
# than its git calls. Its folder goes when the tests' process ends.
@functools.cache
def start_repo():
    folder = tempfile.TemporaryDirectory()
    root = Path(folder.name)
    git(root, "init", "-q", "-b", "main")
    for name, value in [("user.name", "Test"), ("user.email", "test@example.com"), ("core.autocrlf", "false")]:
        git(root, "config", name, value)
    write(root, "tools/run.py", STARTER)
    for tool in ["suite.py", "programs.py", "visible_tests.ps1"]:
        shutil.copy(TOOLS / tool, root / "tools" / tool)
    write(root, "src/a.cpp", "int a;\n" * 20)
    write(root, "docs/a.md", "a")
    write(root, ".gitignore", "build/\n__pycache__/\n")
    git(root, "add", "-A")
    git(root, "commit", "-q", "-m", "start")
    git(root, "checkout", "-q", "-b", "feature")
    write(root, "build/failures.json", "{}")
    return folder


class OwnRepo(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve() / "repo"
        shutil.copytree(start_repo().name, self.root)

    def commit(self, path, text="changed"):
        write(self.root, path, text)
        git(self.root, "add", "-A")
        git(self.root, "commit", "-q", "-m", "changed")


# Whether only docs changed. Whatever is unclear needs the whole suite, and the reason names why.
class OnlyDocs(OwnRepo):
    def assertOnlyDocs(self):
        self.assertIsNone(suite.why_whole(self.root))

    def assertWhole(self, *parts):
        why = suite.why_whole(self.root)
        self.assertIsNotNone(why)
        for part in parts:
            self.assertIn(part, why)

    def test_docs_committed_uncommitted_and_new(self):
        self.commit("docs/a.md")
        self.assertOnlyDocs()
        write(self.root, "docs/a.md", "changed again")
        write(self.root, "docs/new name \u00e5.md", "new")
        self.assertOnlyDocs()

    def test_code_committed(self):
        self.commit("src/a.cpp")
        self.commit("docs/a.md")
        self.assertWhole("src/a.cpp")

    def test_code_not_committed(self):
        self.commit("docs/a.md")
        write(self.root, "src/a.cpp", "changed")
        self.assertWhole("src/a.cpp")

    def test_code_staged(self):
        self.commit("docs/a.md")
        write(self.root, "src/a.cpp", "changed")
        git(self.root, "add", "-A")
        self.assertWhole("src/a.cpp")

    def test_code_new_to_git(self):
        self.commit("docs/a.md")
        write(self.root, "src/new.cpp", "new")
        self.assertWhole("src/new.cpp")

    def test_code_deleted(self):
        self.commit("docs/a.md")
        (self.root / "src/a.cpp").unlink()
        self.assertWhole("src/a.cpp")

    # A file only named like a doc, or beside one.
    def test_other_files_are_no_docs(self):
        for path in ["docs/picture.png", "docs/a.md.py", "docs/cmd"]:
            with self.subTest(path):
                write(self.root, path, "new")
                self.assertWhole(path)
                (self.root / path).unlink()

    # Code renamed to a doc is code removed.
    def test_a_rename_counts_under_both_names(self):
        git(self.root, "mv", "src/a.cpp", "docs/b.md")
        git(self.root, "commit", "-q", "-m", "renamed")
        self.assertWhole("src/a.cpp")

    # What git ignores reaches no merge.
    def test_ignored_files_do_not_count(self):
        self.commit("docs/a.md")
        write(self.root, "build/a.o", "built")
        self.assertOnlyDocs()

    # Code merged into main since the branch left it is not the branch's.
    def test_main_moved_on(self):
        self.commit("docs/a.md")
        git(self.root, "checkout", "-q", "main")
        self.commit("src/a.cpp")
        git(self.root, "checkout", "-q", "feature")
        self.assertOnlyDocs()

    def test_on_main(self):
        git(self.root, "checkout", "-q", "main")
        write(self.root, "docs/a.md", "changed")
        self.assertWhole("main")

    def test_on_no_branch(self):
        self.commit("docs/a.md")
        git(self.root, "checkout", "-q", "--detach")
        self.assertWhole("no branch")

    def test_nothing_changed(self):
        self.assertWhole("nothing")

    def test_git_fails(self):
        self.commit("docs/a.md")
        git(self.root, "branch", "-m", "main", "trunk")
        self.assertWhole("git")
        with tempfile.TemporaryDirectory() as folder:
            self.assertIn("git", suite.why_whole(Path(folder)))

    def test_many_files_are_counted(self):
        for number in range(9):
            write(self.root, f"src/new{number}.cpp", "new")
        self.assertWhole("src/new0.cpp", "6 more")


# The whole script, each job given to a starter that only notes it.
class Runs(OwnRepo):
    # The exit code, what was printed, and the jobs in order. It starts as in the user's terminal, whose PATH has no MSYS2.
    def run_command(self, *command, failures=None):
        write(self.root, "build/failures.json", json.dumps(failures or {}))
        path = os.pathsep.join(part for part in os.environ["PATH"].split(os.pathsep) if "msys64" not in part.lower())
        done = subprocess.run([*map(str, command)], cwd=self.root / "src", capture_output=True, text=True, encoding="utf-8",
                              env={**os.environ, "PATH": path}, timeout=60)
        self.assertEqual(done.stderr, "")
        jobs = self.root / "build/jobs.txt"
        lines = jobs.read_text(encoding="utf-8").splitlines() if jobs.exists() else []
        return done.returncode, done.stdout, [json.loads(line) for line in lines]

    def run_suite(self, *options, failures=None):
        return self.run_command(sys.executable, "-I", "-B", self.root / "tools/suite.py", *options, failures=failures)

    def names(self, jobs):
        return [job["name"] for job in jobs]

    def test_only_docs(self):
        self.commit("docs/a.md")
        code, told, jobs = self.run_suite()
        self.assertEqual((code, self.names(jobs)), (0, [DOCS]))
        self.assertEqual(jobs[0]["command"][-1], "tools/docs_check.py")
        self.assertIn("only docs changed", told.lower())

    def test_the_docs_check_fails(self):
        self.commit("docs/a.md")
        self.assertEqual(self.run_suite(failures={DOCS: 1})[0], 1)

    def test_the_whole_suite(self):
        self.commit("src/a.cpp")
        code, told, jobs = self.run_suite()
        self.assertEqual((code, self.names(jobs)), (0, [BUILD, CPP, PYTHON]))
        self.assertIn("src/a.cpp", told)
        build, cpp, python = [job["command"] for job in jobs]
        self.assertEqual(build, ["make", "BUILD=release", "tests"])
        self.assertEqual(cpp[1:], ["-I", "-B", "tools/cpp_tests.py", "build/release/tests.exe"])
        self.assertEqual(python[1:], ["-I", "-B", "tools/python_tests.py"])
        for job in jobs:
            self.assertEqual(Path(job["folder"]), self.root)
            self.assertIn("ucrt64", job["path"].split(";")[0])

    def test_a_failed_build_stops(self):
        code, told, jobs = self.run_suite(failures={BUILD: 2})
        self.assertEqual((code, self.names(jobs)), (2, [BUILD]))
        self.assertIn(f"Failed: {BUILD}", told)

    # One run shows every failure.
    def test_python_tests_run_after_a_cpp_failure(self):
        code, told, jobs = self.run_suite(failures={CPP: 3})
        self.assertEqual((code, self.names(jobs)), (3, [BUILD, CPP, PYTHON]))
        self.assertIn(f"Failed: {CPP}\n", told)

    def test_a_python_failure_fails_the_suite(self):
        code, told, _ = self.run_suite(failures={PYTHON: 1})
        self.assertEqual(code, 1)
        self.assertIn(f"Failed: {PYTHON}\n", told)

    # Asked for by name, the debug C++ tests run whatever changed; the Python tests are the same in both builds.
    def test_debug_is_cpp_alone(self):
        self.commit("docs/a.md")
        _, _, jobs = self.run_suite("--build", "debug")
        self.assertEqual(self.names(jobs), ["Build tests (debug)", "Tests (debug)"])
        self.assertEqual(jobs[0]["command"], ["make", "BUILD=debug", "tests"])
        self.assertEqual(jobs[1]["command"][-1], "build/tests.exe")

    def test_lanes_reach_both(self):
        _, _, jobs = self.run_suite("--lanes", "3")
        for job in jobs[1:]:
            self.assertEqual(job["command"][-2:], ["--lanes", "3"])

    # The command the user types, its words passed on whole: exactly what was asked, also when only docs changed.
    def test_the_script_passes_arguments_on(self):
        self.commit("docs/a.md")
        script = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", self.root / "tools/visible_tests.ps1"]
        code, _, jobs = self.run_command(*script, "-Arguments", "--only testA testB",
                                         failures={"Tests (release, one by one)": 5})
        self.assertEqual((code, self.names(jobs)), (5, [BUILD, "Tests (release, one by one)"]))
        program, *words = jobs[1]["command"]
        self.assertEqual(Path(program), self.root / "build/release/tests.exe")
        self.assertEqual(words, ["--only", "testA", "testB"])

    def test_the_script_alone(self):
        self.commit("docs/a.md")
        script = ["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", self.root / "tools/visible_tests.ps1"]
        self.assertEqual(self.names(self.run_command(*script)[2]), [DOCS])


if __name__ == "__main__":
    unittest.main()
