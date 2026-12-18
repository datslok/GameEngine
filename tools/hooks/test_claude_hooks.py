"""Tests of tools/hooks/claude_hooks.py, the checks Claude Code runs around Claude's tool calls.

Run from the repo root: python -I tools/hooks/test_claude_hooks.py (docs/architecture/build.md, Claude Code hooks)
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HOOKS_FOLDER = Path(__file__).resolve().parent
sys.path.insert(0, str(HOOKS_FOLDER))

import claude_hooks  # noqa: E402

SCRIPT = HOOKS_FOLDER / "claude_hooks.py"


# Runs the hook script as Claude Code does: the check's name as argument, the event as JSON on stdin, the repo's
# root in CLAUDE_PROJECT_DIR when given.
def run_hook(check, event, project=None):
    environment = dict(os.environ, CLAUDE_PROJECT_DIR=str(project)) if project is not None else None
    return subprocess.run([sys.executable, "-I", str(SCRIPT), check], input=json.dumps(event), capture_output=True,
                          text=True, timeout=60, env=environment)


class CostlyRuns(unittest.TestCase):
    # Every make target and executable flag the user wants asked about first.
    def test_costly_commands_are_named(self):
        for command in ["make golden", "make golden-save GAME=forest", "make gputest-release", "make test-slow",
                        "make test-parked-release", "make yardstick-quick",
                        '$env:PATH = "C:\\msys64\\ucrt64\\bin;" + $env:PATH; make gputest',
                        "build/release/tests.exe --slow", "build/tests.exe --parked", "build/game.exe --golden-check",
                        "build/release/game.exe --cloth-yardstick-dress", "build/release/gputests.exe",
                        "powershell -File tools/visible_tests.ps1 -Arguments --slow",
                        '& "build/release/tests.exe" --slow', "cd build && make golden", "make release; make gputest"]:
            self.assertIsNotNone(claude_hooks.costly_run(command), command)

    # Text that only quotes the costly words runs nothing slow: messages, greps, scripts' strings.
    def test_quoted_words_pass(self):
        for command in ['git commit -m "make test-slow is slow now"', 'git commit -m "x; make golden later"',
                        'grep -n "tests.exe --slow" Makefile',
                        "python -I - <<'PY'\nold = \"| `make test-slow`, `golden*` |\"\nmake golden\nPY\necho done"]:
            self.assertIsNone(claude_hooks.costly_run(command), command)

    # The routine runs pass without a question.
    def test_routine_commands_pass(self):
        for command in ["make", "make release", "make test-release", "make run-release GAME=forest",
                        "powershell -File tools/visible_tests.ps1", "build/release/tests.exe",
                        "git log --grep golden", "grep -n gputest Makefile"]:
            self.assertIsNone(claude_hooks.costly_run(command), command)


class ForbiddenFlags(unittest.TestCase):
    # -DNDEBUG removes the asserts the tests rely on; -ffast-math breaks NaN checks and changes results.
    def test_flags_in_builds_are_blocked(self):
        for command in ['make CXXFLAGS="-O2 -DNDEBUG"', "g++ -ffast-math -c a.cpp", "make EXTRA_FLAGS=-ffast-math",
                        "clang++ -DNDEBUG x.cpp"]:
            self.assertIsNotNone(claude_hooks.forbidden_flags(command), command)

    # Searching for the flags' names is not building with them.
    def test_searches_pass(self):
        for command in ['grep -n -E "NDEBUG|fast-math" Makefile', "make release", 'git log --grep "-ffast-math"']:
            self.assertIsNone(claude_hooks.forbidden_flags(command), command)

    # Makefile edits: the flags in a recipe are blocked, in a comment they are not.
    def test_makefile_text(self):
        self.assertIsNotNone(claude_hooks.forbidden_flags_in_makefile("E:/r/Makefile", "CXXFLAGS += -ffast-math\n"))
        self.assertIsNone(claude_hooks.forbidden_flags_in_makefile(
            "E:/r/Makefile", "# Never -DNDEBUG or -ffast-math (they break the tests).\n"))
        self.assertIsNone(claude_hooks.forbidden_flags_in_makefile("E:/r/src/a.cpp", "// -ffast-math\n"))


class MainBranch(unittest.TestCase):
    # Code changes committed straight onto main skip the branch flow (CLAUDE.md rule 9).
    def test_code_commit_on_main_is_blocked(self):
        self.assertIsNotNone(claude_hooks.main_branch_problem('git commit -m "x"', "main", False,
                                                             ["src/a.cpp", "ROADMAP.md"]))

    # Markdown-only commits on main are the user's practice for docs touch-ups.
    def test_docs_commit_on_main_passes(self):
        self.assertIsNone(claude_hooks.main_branch_problem('git commit -m "x"', "main", False,
                                                          ["ROADMAP.md", "docs/a.md"]))

    # Finishing a merge (after resolving conflicts) commits on main legitimately.
    def test_commit_finishing_a_merge_passes(self):
        self.assertIsNone(claude_hooks.main_branch_problem("git commit --no-edit", "main", True, ["src/a.cpp"]))

    # Feature branches commit freely.
    def test_commit_on_feature_branch_passes(self):
        self.assertIsNone(claude_hooks.main_branch_problem('git commit -m "x"', "claude-hooks", False, ["src/a.cpp"]))

    # Merges into main keep the branch visible in history.
    def test_merge_without_no_ff_is_blocked(self):
        self.assertIsNotNone(claude_hooks.main_branch_problem("git merge claude-hooks", "main", False, []))
        self.assertIsNone(claude_hooks.main_branch_problem("git merge --no-ff claude-hooks -F msg.txt", "main",
                                                          False, []))
        self.assertIsNone(claude_hooks.main_branch_problem("git merge --abort", "main", True, []))
        self.assertIsNone(claude_hooks.main_branch_problem("git merge main", "claude-hooks", False, []))


class LineEndings(unittest.TestCase):
    ROOT = Path("E:/Code/GameEngine")

    # Source folders are CRLF; README.md and other root files keep what they have.
    def test_folders(self):
        for path in ["src/render/a.cpp", "tests/a_test.cpp", "assets/shaders/a.glsl", "tools/hooks/a.py"]:
            self.assertTrue(claude_hooks.wants_crlf(self.ROOT / path, self.ROOT), path)
        for path in ["README.md", "ROADMAP.md", "assets/models/a.obj", "docs/a.md"]:
            self.assertFalse(claude_hooks.wants_crlf(self.ROOT / path, self.ROOT), path)
        self.assertFalse(claude_hooks.wants_crlf(Path("C:/elsewhere/src/a.cpp"), self.ROOT))
        # sh reads a carriage return as part of the command, so git's hooks stay LF.
        self.assertFalse(claude_hooks.wants_crlf(self.ROOT / "tools/githooks/pre-commit", self.ROOT))

    # Bare LF becomes CRLF; existing CRLF is left alone; binary files are not touched.
    def test_conversion(self):
        self.assertEqual(claude_hooks.with_crlf(b"a\nb\r\nc\n"), b"a\r\nb\r\nc\r\n")
        self.assertIsNone(claude_hooks.with_crlf(b"a\r\nb\r\n"))
        self.assertIsNone(claude_hooks.with_crlf(b"\x00\x01\n"))


class LeftoverGames(unittest.TestCase):
    # Claude's copies carry --port 47620; the user's never do.
    def test_only_claudes_copies_count(self):
        processes = [(10, '"build/release/game.exe" --game forest --hidden --port 47620'),
                     (11, "build/release/game.exe --game forest"),
                     (12, "build\\game.exe --port 47613")]
        self.assertEqual(claude_hooks.claudes_games(processes), [10])


class DocsKept(unittest.TestCase):
    # A doc's facts: backticked names, link targets, numbers with a decimal, two digits or a unit (with it); not bare
    # one-digit counts, and a number inside backticks only as the name it is part of.
    def test_facts(self):
        text = ("Still at 0.1 of the screen, 400 m off (`boneTreeWanted`, `BONE_MOST_TREES` 65536), 48 B a record, "
                "3 bones, 1 m, [the plan](docs/research/LEAFGEOMETRY.md), https://example.com/a, `r.Size 0.1`.")
        self.assertEqual(claude_hooks.doc_facts(text),
                         ["`boneTreeWanted`", "`BONE_MOST_TREES`", "`r.Size 0.1`", "docs/research/LEAFGEOMETRY.md",
                          "https://example.com/a", "0.1", "400 m", "65536", "48 B", "1 m"])

    # A fact moved to another doc, or kept reworded around it, is kept; one gone from every doc is named, by the doc
    # it was in. A doc deleted whole loses what no other doc holds.
    def test_vanished(self):
        old = {"docs/a.md": "The cut at `stillShare` 0.1, 400 m before, 48 B.", "docs/gone.md": "Only here: 17 ms."}
        new = {"docs/a.md": "Cut at 0.1 (`stillShare`).", "docs/b.md": "It was 400 m."}
        self.assertEqual(claude_hooks.vanished_facts(old, new), [("docs/a.md", "48 B"), ("docs/gone.md", "17 ms")])
        self.assertEqual(claude_hooks.vanished_facts(old, {**new, "docs/c.md": "48 B, 17 ms"}), [])

    # History keeps history's facts only: the build log naming a fact does not keep it for an architecture file,
    # while a build log part's fact may move to another part or the roadmap.
    def test_history_keeps_only_history(self):
        old = {"docs/architecture/a.md": "Records are 48 B.", "docs/buildlog/x-1.md": "Measured 17 ms."}
        new = {"docs/architecture/a.md": "Records.", "docs/buildlog/x-1.md": "Records went to 48 B.",
               "ROADMAP.md": "17 ms"}
        self.assertEqual(claude_hooks.vanished_facts(old, new), [("docs/architecture/a.md", "48 B")])

    # The reminder names each vanished fact up to a limit, and none when nothing vanished.
    def test_reminder(self):
        self.assertIsNone(claude_hooks.vanished_reminder([]))
        one = claude_hooks.vanished_reminder([("docs/a.md", "48 B")])
        self.assertIn("docs/a.md: 48 B", one)
        many = claude_hooks.vanished_reminder([("docs/a.md", f"{n} ms") for n in range(10, 50)])
        self.assertIn("(and 10 more)", many)
        self.assertNotIn("45 ms", many)


class EndToEnd(unittest.TestCase):
    # A blocked call exits 2 with the reason on stderr; an allowed one exits 0 silently.
    def test_commands_hook(self):
        blocked = run_hook("commands", {"tool_name": "PowerShell", "tool_input": {"command": "make CXXFLAGS=-ffast-math"}})
        self.assertEqual(blocked.returncode, 2)
        self.assertIn("fast-math", blocked.stderr)
        allowed = run_hook("commands", {"tool_name": "Bash", "tool_input": {"command": "make release"}})
        self.assertEqual((allowed.returncode, allowed.stdout), (0, ""))

    # PowerShell pipes put a byte-order mark before the JSON; a hook that crashes would let the call through.
    def test_byte_order_mark_is_read(self):
        event = json.dumps({"tool_name": "Bash", "tool_input": {"command": "g++ -ffast-math a.cpp"}})
        result = subprocess.run([sys.executable, "-I", str(SCRIPT), "commands"], input="﻿" + event,
                                capture_output=True, text=True, encoding="utf-8", timeout=60)
        self.assertEqual(result.returncode, 2, result.stderr)

    # A costly run asks the user through the permission JSON.
    def test_commands_hook_asks(self):
        asked = run_hook("commands", {"tool_name": "Bash", "tool_input": {"command": "make golden"}})
        self.assertEqual(asked.returncode, 0)
        decision = json.loads(asked.stdout)["hookSpecificOutput"]
        self.assertEqual((decision["hookEventName"], decision["permissionDecision"]), ("PreToolUse", "ask"))

    # The line-ending hook rewrites a written file in a CRLF folder, measured from the project's root, not from the
    # shell's folder (a cd into src leaves the shell there).
    def test_line_endings_hook(self):
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "src" / "a.cpp"
            source.parent.mkdir()
            source.write_bytes(b"int a;\nint b;\n")
            result = run_hook("line-endings", {"tool_name": "Write", "cwd": str(source.parent),
                                               "tool_input": {"file_path": str(source)}}, project=folder)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(source.read_bytes(), b"int a;\r\nint b;\r\n")

    # The process listing finds a live process by its command line (a stand-in named like the check asks).
    def test_process_listing(self):
        sleeper = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)", "--port", "47620"])
        try:
            found = claude_hooks.processes_named(Path(sys.executable).name)
            self.assertIn(sleeper.pid, [pid for pid, line in found if "--port 47620" in line])
        finally:
            sleeper.kill()
            sleeper.wait()


# Which paths are code a test comes before, and which are tests.
class CodeAndTests(unittest.TestCase):
    def test_code(self):
        for path in ["src/math/vec3.h", "src/games/forest/forest.cpp", "assets/shaders/wind.glsl",
                     "assets/shaders/a.comp", "assets/shaders/a.mesh", "assets/shaders/a.vert", "assets/shaders/a.frag",
                     "tools/docs_check.py", "tools/hooks/claude_hooks.py"]:
            self.assertTrue(claude_hooks.is_tested_code(path), path)
        for path in ["src/render/CLAUDE.md", "tests/vec_test.cpp", "tools/test_docs_check.py", "makefile",
                     "settings.cfg", "ROADMAP.md", "external/x/x.cpp", "assets/stars/x.csv", "tools/visible_tests.ps1"]:
            self.assertFalse(claude_hooks.is_tested_code(path), path)

    def test_tests(self):
        for path in ["tests/vec_test.cpp", "tests/demo_helpers.h", "tests/gpu/a.cpp", "tools/test_docs_check.py",
                     "tools/hooks/test_claude_hooks.py"]:
            self.assertTrue(claude_hooks.is_test(path), path)
        for path in ["tests/CLAUDE.md", "src/test_x.cpp", "tools/docs_check.py", "tools/test_notes.md"]:
            self.assertFalse(claude_hooks.is_test(path), path)


# Tests before code, in a repo of its own holding a copy of the script, on a branch `feature` off `main`.
class TestsFirst(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.git("init", "-q", "-b", "main")
        self.git("config", "user.name", "Test")
        self.git("config", "user.email", "test@example.com")
        self.git("config", "core.autocrlf", "false")
        self.write("tools/hooks/claude_hooks.py", SCRIPT.read_text(encoding="utf-8"))
        self.write("src/a.cpp", "int a;")
        self.write("tests/a_test.cpp", "// a")
        self.commit("start")
        self.git("checkout", "-q", "-b", "feature")

    def git(self, *arguments):
        subprocess.run(["git", "-C", str(self.root), *arguments], check=True, capture_output=True)

    def write(self, path, text):
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(text, encoding="utf-8")

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", message)

    # Runs the repo's copy of the script, from a subfolder, as after a cd.
    def run_copy(self, check, tool_input):
        return subprocess.run([sys.executable, "-I", str(self.root / "tools/hooks/claude_hooks.py"), check],
                              input=json.dumps({"tool_input": tool_input}), capture_output=True, text=True, timeout=60,
                              cwd=self.root / "src")

    def assertEdit(self, path, refused):
        result = self.run_copy("tests-first", {"file_path": str(self.root / path)})
        self.assertEqual(result.returncode, 2 if refused else 0, result.stderr)
        return result.stderr

    def assertCommit(self, message, refused):
        result = self.run_copy("commands", {"command": f'git add -A && git commit -m "{message}"'})
        self.assertEqual(result.returncode, 2 if refused else 0, result.stderr)
        return result.stderr

    # Code, existing or new, is refused on a fresh branch; everything else is let through.
    def test_code_refused_without_a_test(self):
        reason = self.assertEdit("src/a.cpp", refused=True)
        self.assertIn("git config branch.feature.noNewTests", reason)
        self.assertEdit("src/new.cpp", refused=True)
        self.assertEdit("tests/a_test.cpp", refused=False)
        self.assertEdit("ROADMAP.md", refused=False)

    def test_files_outside_the_repo_are_let_through(self):
        with tempfile.TemporaryDirectory() as other:
            result = self.run_copy("tests-first", {"file_path": str(Path(other) / "src" / "a.cpp")})
            self.assertEqual(result.returncode, 0, result.stderr)

    # A test changed, new or already committed opens the code; one deleted does not.
    def test_changed_test_opens_the_code(self):
        self.write("tests/a_test.cpp", "// changed")
        self.assertEdit("src/a.cpp", refused=False)
        self.commit("the tests")
        self.assertEdit("src/a.cpp", refused=False)

    def test_new_test_opens_the_code(self):
        self.write("tests/b/b_test.cpp", "// new")
        self.assertEdit("src/a.cpp", refused=False)

    def test_deleted_test_opens_nothing(self):
        (self.root / "tests/a_test.cpp").unlink()
        self.assertEdit("src/a.cpp", refused=True)

    # A test counts until the next code commit; a commit of docs does not use it up.
    def test_each_code_commit_needs_its_own_test(self):
        self.write("tests/a_test.cpp", "// step 1")
        self.commit("tests")
        self.write("ROADMAP.md", "step 1")
        self.commit("docs")
        self.assertEdit("src/a.cpp", refused=False)
        self.write("src/a.cpp", "int step1;")
        self.commit("step 1")
        self.assertEdit("src/a.cpp", refused=True)
        self.write("ROADMAP.md", "ticked")
        self.commit("docs")
        self.assertEdit("src/a.cpp", refused=True)
        self.write("tests/a_test.cpp", "// step 2")
        self.assertEdit("src/a.cpp", refused=False)

    # Tests that came from main by a merge are not this branch's.
    def test_merged_tests_do_not_count(self):
        self.write("ROADMAP.md", "ours")
        self.commit("docs")
        self.git("checkout", "-q", "main")
        self.write("tests/a_test.cpp", "// main's")
        self.commit("main's test")
        self.git("checkout", "-q", "feature")
        self.git("merge", "-q", "--no-ff", "-m", "Merge main", "main")
        self.assertEdit("src/a.cpp", refused=True)

    # Nor are the tests of another branch merged in, whose commits main does not hold.
    def test_tests_of_another_merged_branch_do_not_count(self):
        self.write("ROADMAP.md", "ours")
        self.commit("docs")
        self.git("checkout", "-q", "-b", "other", "main")
        self.write("tests/a_test.cpp", "// the other's")
        self.commit("the other's test")
        self.git("checkout", "-q", "feature")
        self.git("merge", "-q", "--no-ff", "-m", "Merge other", "other")
        self.assertEdit("src/a.cpp", refused=True)

    # While a merge is being resolved, its conflicts are edited and committed freely.
    def test_resolving_a_merge_is_let_through(self):
        self.write("src/a.cpp", "int ours;")
        self.commit("ours")
        self.git("checkout", "-q", "main")
        self.write("src/a.cpp", "int theirs;")
        self.commit("theirs")
        self.git("checkout", "-q", "feature")
        subprocess.run(["git", "-C", str(self.root), "merge", "main"], capture_output=True)
        self.assertEdit("src/a.cpp", refused=False)
        self.assertCommit("Merge main", refused=False)

    # A reason opens the code, must stand in the commit's message, and is used up by that commit.
    def test_a_reason_opens_one_commit(self):
        self.git("config", "branch.feature.noNewTests", "a rename")
        self.assertEdit("src/a.cpp", refused=False)
        self.write("src/a.cpp", "int b;")
        self.assertIn("No new tests: a rename", self.assertCommit("b", refused=True))
        self.assertCommit("b. No new tests: a rename", refused=False)
        self.commit("b. No new tests: a rename")
        self.assertIn("used", self.assertEdit("src/a.cpp", refused=True))
        self.git("config", "branch.feature.noNewTests", "a comment")
        self.assertEdit("src/a.cpp", refused=False)

    # A reason left standing beside a test would open the next step too, so the commit must name it or drop it.
    def test_a_reason_beside_a_test_is_not_left_standing(self):
        self.git("config", "branch.feature.noNewTests", "a rename")
        self.write("tests/a_test.cpp", "// changed")
        self.write("src/a.cpp", "int b;")
        self.assertIn("--unset", self.assertCommit("b", refused=True))

    def test_an_empty_reason_is_none(self):
        self.git("config", "branch.feature.noNewTests", " ")
        self.assertEdit("src/a.cpp", refused=True)

    # main takes no reason: code starts on a branch.
    def test_main_takes_no_reason(self):
        self.git("checkout", "-q", "main")
        self.git("config", "branch.main.noNewTests", "a rename")
        self.assertIn("branch", self.assertEdit("src/a.cpp", refused=True))

    # The commit catches code a script wrote, the first changed file and a new one alike, and lets docs through.
    def test_commit_catches_code_written_by_a_script(self):
        self.write("ROADMAP.md", "docs")
        self.assertCommit("docs", refused=False)
        self.write("src/a.cpp", "int b;")
        self.assertIn("src/a.cpp", self.assertCommit("b", refused=True))
        self.write("tests/a_test.cpp", "// changed")
        self.assertCommit("b", refused=False)

    def test_commit_catches_a_new_file(self):
        self.write("src/new/b.cpp", "int b;")
        self.assertIn("src/new/b.cpp", self.assertCommit("b", refused=True))


if __name__ == "__main__":
    unittest.main(verbosity=1)
