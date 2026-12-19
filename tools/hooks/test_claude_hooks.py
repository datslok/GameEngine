"""Tests of tools/hooks/claude_hooks.py, the checks Claude Code runs around Claude's tool calls.

Run from the repo root: python -I tools/hooks/test_claude_hooks.py (docs/architecture/build.md, Claude Code hooks)
"""

import functools
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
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
                        '& "build/release/tests.exe" --slow', "cd build && make golden", "make release; make gputest",
                        "python -I tools/run.py --name Golden -- make golden"]:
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
                        "git log --grep golden", "grep -n gputest Makefile", "cmake --build build/cmake --config Debug",
                        "cmake --build build/cmake --target gputests"]:  # builds the GPU tests, runs nothing
            self.assertIsNone(claude_hooks.costly_run(command), command)


# Slow commands run through tools/run.py, so the user sees them in the progress window and they run at low priority.
class OutsideTheWindow(unittest.TestCase):
    STARTER = "python -I tools/run.py --name Job -- "

    # Builds and tests, however they are called, and whatever stands before them.
    SLOW = ["make", "make release 2>&1", "make -j16 BUILD=release tests", "cd src && make", "make -n; make", "nice -n 10 make",
            '$env:PATH = "C:\\msys64\\ucrt64\\bin;" + $env:PATH; make release', "cmake --build --preset debug --target game",
            "ninja -C build/cmake -v", "g++ -std=c++23 a.cpp", "build/tests.exe --only testVec3", '& "build/release/tests.exe"',
            "build/gputests.exe", "python -I -B tools/python_tests.py", "python -I tools/hooks/test_claude_hooks.py",
            "python tools\\test_run.py", "make test-release", "$log = make release", "mingw32-make", "make test-scene",
            "python -I tools/plant_bugs.py bugs.txt --build release",
            "python -I -B tools/cpp_tests.py build/release/tests.exe"]

    def test_slow_commands_are_refused(self):
        for command in [*self.SLOW, 'bash -c "make release"', 'powershell -NoProfile -Command "make; echo done"']:
            self.assertIsNotNone(claude_hooks.outside_the_window(command, False), command)

    # The same through the starter, its path quoted or not, also inside a shell it starts.
    def test_through_the_starter_they_pass(self):
        for command in [self.STARTER + "make release", self.STARTER + "build/tests.exe --only testVec3",
                        'python -I "tools/run.py" --name "Build it" -- make release 2>&1 | tail -5',
                        'python -I "E:/Code/GameEngine/tools/run.py" -- make', self.STARTER + 'bash -c "make && build/tests.exe"',
                        "timeout 600 " + self.STARTER + "ninja -C build/cmake", "powershell -File tools/visible_tests.ps1"]:
            for background in [False, True]:
                self.assertIsNone(claude_hooks.outside_the_window(command, background), command)

    # The starter covers its own command, not the next one on the line.
    def test_the_command_after_the_starters_is_refused(self):
        self.assertIsNotNone(claude_hooks.outside_the_window(self.STARTER + "make && build/tests.exe", False))

    # Asking a build tool something builds nothing; naming one runs nothing; another repo has no starter of ours.
    def test_quick_commands_pass(self):
        for command in ["make -n release", "make -pn", "make --version", "make --dry-run", "ninja -n -C build/cmake", "ninja --version",
                        "ninja -C build/cmake -t deps", "cmake --preset mewton", "cmake --version", "g++ --version",
                        "g++ -print-prog-name=as", 'git commit -m "make release"', "grep -n make CLAUDE.md", "which make",
                        "Get-Process game,tests,make,ninja", "build/release/game.exe --port 47620 --send quit",
                        "cat tools/python_tests.py", "python -I tools/docs_check.py", "cd E:/Code/Caracal && ninja -C build/debug"]:
            self.assertIsNone(claude_hooks.outside_the_window(command, False), command)

    # Sent to the background, anything but the game goes through the starter: the user can't see it otherwise.
    def test_background_commands_are_refused(self):
        for command in ["python -I measure.py", "powershell -File measure.ps1", "git status; python -I measure.py"]:
            self.assertIsNone(claude_hooks.outside_the_window(command, False), command)
            self.assertIn("--normal-priority", claude_hooks.outside_the_window(command, True), command)  # it may measure time
        for command in [self.STARTER + "python -I measure.py", "build/release/game.exe --hidden --port 47620"]:
            self.assertIsNone(claude_hooks.outside_the_window(command, True), command)

    # make run starts the game at the build's priority: refused through the starter too, which lowers it.
    def test_make_run_is_refused(self):
        for command in ["make run", "make run-release GAME=forest", self.STARTER + "make run"]:
            self.assertIn("game.exe", claude_hooks.outside_the_window(command, False) or "passed", command)

    # The refusal gives the command to run instead, its quotes kept and redirections left out.
    def test_the_refusal_gives_the_command(self):
        self.assertIn("python -I tools/run.py --name \"...\" -- make -j16 release\n",
                      claude_hooks.outside_the_window("cd src; make -j16 release 2>&1 | tail", False) + "\n")
        self.assertIn('-- g++ "a b.cpp" -o x\n', claude_hooks.outside_the_window('g++ "a b.cpp" -o x > log.txt', False) + "\n")
        self.assertIn("--normal-priority -- make yardstick-quick", claude_hooks.outside_the_window("make yardstick-quick", False))


class ForbiddenFlags(unittest.TestCase):
    # -DNDEBUG removes the asserts the tests rely on; -ffast-math breaks NaN checks and changes results.
    def test_flags_in_builds_are_blocked(self):
        for command in ['make CXXFLAGS="-O2 -DNDEBUG"', "g++ -ffast-math -c a.cpp", "make EXTRA_FLAGS=-ffast-math",
                        "clang++ -DNDEBUG x.cpp", "g++ -D NDEBUG a.cpp", "g++ -Ofast a.cpp", "cd x && gcc -Ofast a.c",
                        "python -I tools/run.py --name Build -- make X=-Ofast",
                        'cmake -S . -B build/cmake -DCMAKE_CXX_FLAGS="-O2 -DNDEBUG"',
                        "cmake -DCMAKE_C_FLAGS_RELEASE=-Ofast build/cmake", "ninja -C build/cmake X=-ffast-math"]:
            self.assertIsNotNone(claude_hooks.forbidden_flags(command), command)

    # A flags variable reaches the build after it, however the shell sets it.
    def test_flags_variables_are_blocked(self):
        for command in ["CXXFLAGS=-DNDEBUG make", "export CXXFLAGS=-DNDEBUG; make", "CXXFLAGS=-Ofast; g++ $CXXFLAGS a.cpp",
                        '$env:CXXFLAGS = "-O2 -DNDEBUG"; make', "export LDFLAGS+=-ffast-math"]:
            self.assertIsNotNone(claude_hooks.forbidden_flags(command), command)

    # A shell given its commands as text runs them too.
    def test_builds_in_another_shell_are_blocked(self):
        for command in ['bash -c "make X=-ffast-math"', "sh -lc 'cd x && g++ -DNDEBUG a.cpp'",
                        'powershell -NoProfile -Command "make X=-DNDEBUG"', "powershell -Command make X=-DNDEBUG",
                        "bash -c \"bash -c 'make X=-Ofast'\""]:
            self.assertIsNotNone(claude_hooks.forbidden_flags(command), command)
        for command in ['bash -c "grep -e -DNDEBUG makefile"', "bash -c", 'bash -c "make" && echo "-DNDEBUG"']:
            self.assertIsNone(claude_hooks.forbidden_flags(command), command)

    # Naming a flag is not building with it, also beside a build's name or a build.
    def test_naming_the_flags_passes(self):
        for command in ['grep -n -E "NDEBUG|fast-math" Makefile', "make release", 'git log --grep "-ffast-math"',
                        'git commit -m "makefile: never -DNDEBUG in make"', 'echo "g++ -ffast-math is blocked"',
                        "grep -n -e -DNDEBUG makefile", "cat > notes.md <<'END'\nmake X=-DNDEBUG\nEND",
                        "cmake --build build/cmake --config Release", "cmake -DNDEBUGGER=1 .",
                        "make # never -DNDEBUG", 'make && git commit -m "no -ffast-math"',
                        'echo "CXXFLAGS=-DNDEBUG"', "g++ -DNDEBUGGER -Ofaster a.cpp"]:
            self.assertIsNone(claude_hooks.forbidden_flags(command), command)

    # Build files: the flags are blocked where they reach a build, in a comment they are not.
    def test_build_file_text(self):
        for path, text in [("E:/r/Makefile", "CXXFLAGS += -ffast-math\n"), ("E:/r/makefile", "CXXFLAGS += -Ofast\n"),
                           ("E:/r/CMakeLists.txt", 'set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")\n'),
                           ("E:/r/cmakelists.txt", "add_compile_options(-Ofast)\n"),
                           ("E:/r/tools/flags.cmake", "add_compile_options(-ffast-math) # faster\n"),
                           ("E:/r/CMakePresets.json", '{ "CMAKE_C_FLAGS_RELEASE": "-O2 -DNDEBUG" }\n'),
                           ("E:/r/CMakeUserPresets.json", '{ "name": "#1", "CMAKE_CXX_FLAGS": "-Ofast" }\n')]:
            self.assertIsNotNone(claude_hooks.forbidden_flags_in_build_file(path, text), (path, text))
        for path, text in [("E:/r/Makefile", "# Never -DNDEBUG or -ffast-math (they break the tests).\n"),
                           ("E:/r/CMakeLists.txt", "# CMake's own flags hold -DNDEBUG, so ours replace them.\n"),
                           ("E:/r/CMakeLists.txt", 'set(CMAKE_CXX_FLAGS_RELEASE "-O2 -g")\n'),
                           ("E:/r/src/a.cpp", "// -ffast-math\n"), ("E:/r/docs/CMakeLists.txt.md", "-DNDEBUG\n")]:
            self.assertIsNone(claude_hooks.forbidden_flags_in_build_file(path, text), (path, text))

    # CMake defines a macro by its bare name, without -D; undefining it, or a longer name, is fine.
    def test_cmake_definitions(self):
        for path, text in [("E:/r/CMakeLists.txt", "target_compile_definitions(engine PRIVATE NDEBUG)\n"),
                           ("E:/r/x.cmake", "add_compile_definitions(NDEBUG=1)\n")]:
            self.assertIsNotNone(claude_hooks.forbidden_flags_in_build_file(path, text), text)
        for text in ["add_compile_options(-UNDEBUG)\n", "add_compile_definitions(NDEBUGGER)\n", "# NDEBUG\n"]:
            self.assertIsNone(claude_hooks.forbidden_flags_in_build_file("E:/r/CMakeLists.txt", text), text)


# A command line as the programs it runs, their words without quotes.
class CommandLines(unittest.TestCase):
    def programs(self, line):
        return [command.words for command in claude_hooks.commands_run(line)]

    # Quoted text stays one word, so nothing inside a message counts as a command.
    def test_quotes(self):
        self.assertEqual(self.programs('git commit -m "a; git push" && ls \'b c\''),
                         [["git", "commit", "-m", "a; git push"], ["ls", "b c"]])
        self.assertEqual(self.programs("git commit -m @'\nit's; git push\n'@\ngit status"),
                         [["git", "commit", "-m", "it's; git push"], ["git", "status"]])

    # A heredoc's body runs nothing; what follows its opening word on the line does.
    def test_heredocs(self):
        self.assertEqual(self.programs("python - <<'PY' && git push\ngit commit\nPY\nls"),
                         [["python", "-"], ["git", "push"], ["ls"]])

    # A comment runs nothing, and its apostrophe opens no quote.
    def test_comments(self):
        self.assertEqual(self.programs("# don't\ngit push # it's done\nls"), [["git", "push"], ["ls"]])

    # Programs inside loops, groups and wrappers, after a call operator, a variable or a lone &.
    def test_words_before_a_program(self):
        for line in ["(git push)", "{ git push; }", "for f in a; do git push; done", "if true; then git push; fi",
                     "timeout 60 git push", "nice -n 10 git push", "X=1 git push", '& "git.exe" push', "ls & git push",
                     "ls 2>&1 | git push", "git \\\n push"]:
            found = [command for command in claude_hooks.commands_run(line) if command.program == "git"]
            self.assertEqual([command.words[1:] for command in found], [["push"]], line)

    # A find's escaped brackets and ending belong to it.
    def test_escaped_brackets(self):
        self.assertEqual(len(self.programs("find . \\( -name a \\) -exec sed -i s/a/b/ {} \\;")), 1)

    # Only && says the command before worked, also when the line breaks after it.
    def test_after_success(self):
        commands = claude_hooks.commands_run("a && b &&\nc; d || e | f")
        self.assertEqual([command.after_success for command in commands], [False, True, True, False, False, False])


# sed -i says nothing when its text isn't found.
class SedInPlace(unittest.TestCase):
    def test_repo_files_are_refused(self):
        root = claude_hooks.REPO_ROOT.as_posix()
        for command in ["sed -i 's/a/b/' src/a.cpp", "sed -i.bak s/a/b/ src/a.cpp", "sed -Ei 's/a b/c/' \"src/a.cpp\"",
                        "sed --in-place -e s/a/b/ src/a.cpp", "cd src && sed -i s/a/b/ a.cpp", f"sed -i s/a/b/ {root}/a.md",
                        f"sed -i s/a/b/ /{root[0].lower()}{root[2:]}/a.md", "for f in src/*; do sed -i s/a/b/ $f; done",
                        "grep -rl a src | xargs sed -i s/a/b/", "grep -rl a src | xargs -n 1 sed -i s/a/b/",
                        "find src -name '*.cpp' -exec sed -i s/a/b/ {} +"]:
            self.assertIsNotNone(claude_hooks.sed_in_place(command), command)

    def test_reading_and_files_elsewhere_pass(self):
        for command in ["sed -n 1,5p src/a.cpp", "sed 's/-i/b/' src/a.cpp", "sed -e s/i/j/ src/a.cpp > /c/Temp/b",
                        "sed -i 's/a/b/' C:/Temp/a.txt", "sed -i s/a/b/ /c/Temp/a.txt", "cd /c/Temp && sed -i s/a/b/ a.txt",
                        "find /c/Temp -name '*.txt' -exec sed -i s/a/b/ {} +", 'git commit -m "no sed -i src/a.cpp"',
                        "grep 'sed -i' src/a.cpp", "ls | xargs sed -n 1p"]:
            self.assertIsNone(claude_hooks.sed_in_place(command), command)


# Nothing is committed on main but the end of a merge (CLAUDE.md rule 9), docs included.
class MainBranch(unittest.TestCase):
    def problem(self, line, branch="main", merging=False):
        return claude_hooks.main_branch_problem(line, branch, merging, {"main", "feature"})

    def test_commits_on_main_are_refused(self):
        for line in ['git commit -m "x"', "git add -A && git commit -m x", "git -c a.b=c commit -m x", "git revert HEAD",
                     "git cherry-pick abc"]:
            self.assertIsNotNone(self.problem(line), line)

    # Finishing a merge (after resolving conflicts) commits on main legitimately.
    def test_commit_finishing_a_merge_passes(self):
        self.assertIsNone(self.problem("git commit --no-edit", merging=True))

    def test_feature_branch_passes(self):
        self.assertIsNone(self.problem('git commit -m "x"', "feature"))
        self.assertIsNone(self.problem("git merge main", "feature"))

    # Merges into main keep the branch visible in history.
    def test_merge_without_no_ff_is_refused(self):
        self.assertIsNotNone(self.problem("git merge feature"))
        self.assertIsNotNone(self.problem('git merge feature -m "no --no-ff here"'))
        for line in ["git merge --no-ff feature -F msg.txt", "git merge --abort", "git merge-base main feature"]:
            self.assertIsNone(self.problem(line), line)

    # A branch made or left earlier in the line counts, surely only through a chain of &&: after ; or a line break
    # the commit runs even when the switch failed.
    def test_switches_in_the_line(self):
        for line in ["git checkout -b x && git commit -m x", "git switch -c x && git add -A && git commit -m x",
                     "git checkout feature && git commit -m x"]:
            self.assertIsNone(self.problem(line), line)
        for line in ["git checkout -b x; git commit -m x", "git checkout -b x\ngit commit -m x",
                     "git checkout feature && ls; git commit -m x"]:
            self.assertIsNotNone(self.problem(line), line)
        for line in ["git checkout main && git commit -m x", "git switch main; git commit -m x",
                     "git checkout main && git merge feature", "git checkout main -- && git commit -m x"]:
            self.assertIsNotNone(self.problem(line, "feature"), line)
        self.assertIsNone(self.problem("git checkout main -- a.md && git commit -m x", "feature"))

    # Another repo's main is not ours.
    def test_other_repos_pass(self):
        self.assertIsNone(self.problem("git -C /c/Temp/x commit -m x"))
        self.assertIsNone(self.problem("cd C:/Temp/x && git commit -m x"))


# A merge or push while files are uncommitted leaves their work out.
class UncommittedFiles(unittest.TestCase):
    def test_merge_and_push_are_refused(self):
        for line in ["git push origin main", "git merge --no-ff x", "git commit -m x; git push", "git push && git commit -m x",
                     "git commit -m x | tail -1 && git push"]:
            self.assertIn("src/a.cpp", claude_hooks.uncommitted_problem(line, ["src/a.cpp"]) or "", line)

    def test_passing(self):
        for line in ["git commit -m x && git push", "git merge --abort", "git merge --continue", "git status",
                     "git push origin --delete x", "git push -d origin x", 'git commit -m "git push"']:
            self.assertIsNone(claude_hooks.uncommitted_problem(line, ["src/a.cpp"]), line)
        self.assertIsNone(claude_hooks.uncommitted_problem("git push", []))


# Which commands throw uncommitted work away.
class Discarding(unittest.TestCase):
    def discards(self, line):
        known = {"main", "HEAD", "HEAD~1", "abc123"}
        return [command.text for command in claude_hooks.discarding_commands(line, known.__contains__)]

    def test_discarding(self):
        for line in ["git checkout -- src/a.cpp", "git checkout src/a.cpp", "git checkout .", "git checkout HEAD src/a.cpp",
                     "git checkout HEAD~1 -- src/a.cpp", "git checkout -f main", "git -C E:/Code/GameEngine checkout -- a",
                     "git restore src/a.cpp", "git restore --staged --worktree a", "git restore -SW a", "git stash",
                     "git stash push -u", "git stash pop", "git stash drop", "git stash clear", "git reset --hard",
                     "git reset --hard HEAD~1", "git reset --merge", "git clean -fd", "git switch -f main",
                     "git switch --discard-changes main"]:
            if "GameEngine" in line:
                line = line.replace("E:/Code/GameEngine", claude_hooks.REPO_ROOT.as_posix())
            self.assertEqual(len(self.discards(line)), 1, line)

    def test_keeping(self):
        for line in ["git checkout main", "git checkout -b x", "git checkout -b x main", "git checkout abc123", "git switch main",
                     "git checkout -", "git restore --staged a", "git restore -S a", "git stash list", "git stash show -p",
                     "git reset", "git reset HEAD a", "git reset --soft HEAD~1", "git clean -n", "git clean -nd",
                     "git clean --dry-run -d", "git -C /c/Temp/x reset --hard", 'git commit -m "git reset --hard"']:
            self.assertEqual(self.discards(line), [], line)

    # In a chain the save would miss what the line itself wrote before; a cd writes nothing.
    def test_chains_are_refused(self):
        never = lambda word: False
        for line in ["git stash && make && git stash pop", "echo a > b; git checkout -- b", "git reset --hard | tail -1"]:
            self.assertIsNotNone(claude_hooks.discarding_problem(line, never), line)
        for line in ["git stash", f"cd {claude_hooks.REPO_ROOT.as_posix()} && git checkout -- b", "make && git status"]:
            self.assertIsNone(claude_hooks.discarding_problem(line, never), line)

    # Ignored files (settings.cfg, the forest's assets) are in no save, so clean may not take them.
    def test_cleaning_ignored_files_is_refused(self):
        never = lambda word: False
        for line in ["git clean -fdx", "git clean -fX", "cd src && git clean -xf"]:
            self.assertIn("ignored", claude_hooks.discarding_problem(line, never) or "", line)
        self.assertIsNone(claude_hooks.discarding_problem("git clean -fd", never))


class LineEndings(unittest.TestCase):
    # CRLF becomes LF; a carriage return alone is left, as no line ends there; binary files are not touched.
    def test_conversion(self):
        self.assertEqual(claude_hooks.with_lf(b"a\r\nb\rb\nc\r\n"), b"a\nb\rb\nc\n")
        self.assertIsNone(claude_hooks.with_lf(b"a\nb\rc\n"))
        self.assertIsNone(claude_hooks.with_lf(b"\x00\x01\r\n"))

    # Every tracked text file is LF, and git gives it so on any PC. Git alone misses a CRLF file holding a carriage
    # return by itself: it takes that for a binary file, as it did src/scene/culling.h.
    def test_the_repo_is_lf(self):
        root = claude_hooks.REPO_ROOT

        def listed(*words, given=None):
            return subprocess.run(["git", *words], cwd=root, input=given, capture_output=True, check=True).stdout

        names = listed("ls-files", "-z")
        files = [name for name in names.decode("utf-8").split("\0") if name and (root / name).is_file()]
        self.assertGreater(len(files), 1000)
        with_returns = [name for name in files if b"\r" in (data := (root / name).read_bytes()) and b"\0" not in data]
        self.assertEqual(with_returns, [], "carriage returns: write these files with LF")
        endings = listed("check-attr", "-z", "--stdin", "eol", given=names).decode("utf-8").split("\0")[2::3]
        self.assertEqual(set(endings), {"lf"})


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
        allowed = run_hook("commands", {"tool_name": "Bash", "tool_input": {"command": "git status"}})
        self.assertEqual((allowed.returncode, allowed.stdout), (0, ""))

    # A slow command outside the window is refused with the command to run instead, and so is an unseen background one.
    def test_commands_hook_keeps_to_the_window(self):
        for tool_input, code in [({"command": "make release"}, 2), ({"command": "python -I tools/run.py -- make release"}, 0),
                                 ({"command": "python -I measure.py", "run_in_background": True}, 2),
                                 ({"command": "python -I measure.py", "run_in_background": False}, 0)]:
            result = run_hook("commands", {"tool_name": "Bash", "tool_input": tool_input})
            self.assertEqual(result.returncode, code, tool_input)
            self.assertEqual("tools/run.py" in result.stderr, code == 2, tool_input)

    # An Edit's and a Write's text are both read, in the one check every edit runs.
    def test_edits_hook_reads_build_files(self):
        path = str(claude_hooks.REPO_ROOT / "CMakeLists.txt")
        for tool, field in [("Edit", "new_string"), ("Write", "content")]:
            blocked = run_hook("edits", {"tool_name": tool, "tool_input": {"file_path": path, field: "-DNDEBUG"}})
            self.assertEqual(blocked.returncode, 2, tool)
            self.assertIn("CMakeLists.txt", blocked.stderr)
            allowed = run_hook("edits", {"tool_name": tool, "tool_input": {"file_path": path, field: "-O2 -g"}})
            self.assertEqual((allowed.returncode, allowed.stderr), (0, ""), tool)

    # PowerShell pipes put a byte-order mark before the JSON; a hook that crashes would let the call through.
    def test_byte_order_mark_is_read(self):
        event = json.dumps({"tool_name": "Bash", "tool_input": {"command": "g++ -ffast-math a.cpp"}})
        result = subprocess.run([sys.executable, "-I", str(SCRIPT), "commands"], input="﻿" + event,
                                capture_output=True, text=True, encoding="utf-8", timeout=60)
        self.assertEqual(result.returncode, 2, result.stderr)

    # A costly run asks the user through the permission JSON.
    def test_commands_hook_asks(self):
        asked = run_hook("commands", {"tool_name": "Bash", "tool_input": {"command": "python -I tools/run.py -- make golden"}})
        self.assertEqual(asked.returncode, 0)
        decision = json.loads(asked.stdout)["hookSpecificOutput"]
        self.assertEqual((decision["hookEventName"], decision["permissionDecision"]), ("PreToolUse", "ask"))

    # The line-ending hook rewrites a written file anywhere in the project, measured from its root, not from the shell's
    # folder (a cd into src leaves the shell there); a file outside it keeps its endings.
    def test_line_endings_hook(self):
        with tempfile.TemporaryDirectory() as folder:
            project = Path(folder) / "project"
            for path, expected in [("project/src/a.cpp", b"a\nb\n"), ("project/README.md", b"a\nb\n"),
                                   ("project/docs/a.md", b"a\nb\n"), ("elsewhere/a.cpp", b"a\r\nb\r\n")]:
                file = Path(folder) / path
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(b"a\r\nb\r\n")
                result = run_hook("line-endings", {"tool_name": "Write", "cwd": str(project / "src"),
                                                   "tool_input": {"file_path": str(file)}}, project=project)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(file.read_bytes(), expected, path)

    # The process listing finds a live process by its command line (a stand-in named like the check asks).
    def test_process_listing(self):
        sleeper = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)", "--port", "47620"])
        try:
            found = claude_hooks.processes_named(Path(sys.executable).name)
            self.assertIn(sleeper.pid, [pid for pid, line in found if "--port 47620" in line])
        finally:
            sleeper.kill()
            sleeper.wait()


# A question for the user waits until plan-change was loaded this session.
class Decisions(unittest.TestCase):
    QUESTION = "Found it.\n\n**Decision needed:** A or B?"
    LOADED = json.dumps({"type": "assistant", "message": {"content": [
        {"type": "text", "text": "Loading."},
        {"type": "tool_use", "name": "Skill", "input": {"skill": "plan-change"}}]}})
    TYPED = json.dumps({"type": "user", "message": {"content": "<command-name>/plan-change</command-name>"}})

    # Runs the check on a session's log of these lines (None: no such file), ending with `reply`.
    def stop(self, reply, lines=(), **event):
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / "session.jsonl"
            if lines is not None:
                log.write_text("\n".join(lines) + "\n", encoding="utf-8")
            return run_hook("decisions", {"transcript_path": str(log), "last_assistant_message": reply, **event})

    def assertHeld(self, result):
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("plan-change", result.stderr)

    def assertPasses(self, result):
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_question_without_the_skill_is_held(self):
        self.assertHeld(self.stop(self.QUESTION))
        self.assertHeld(self.stop("Decision needed: mistake at 3. A or B?"))
        self.assertHeld(self.stop("## Decision needed: A or B?"))

    def test_loading_the_skill_opens_it(self):
        self.assertPasses(self.stop(self.QUESTION, [self.LOADED]))
        self.assertPasses(self.stop(self.QUESTION, [self.TYPED]))

    # Another skill, the skill only named, or a tool's result quoting the command is no load.
    def test_what_is_no_load(self):
        other = self.LOADED.replace('"plan-change"', '"add-test"')
        named = json.dumps({"type": "user", "message": {"content": "what does plan-change do?"}})
        quoted = json.dumps({"type": "assistant", "message": {"content": "<command-name>/plan-change</command-name>"}})
        self.assertHeld(self.stop(self.QUESTION, [other, named, quoted]))

    def test_replies_without_the_heading_pass(self):
        self.assertPasses(self.stop("All done."))
        self.assertPasses(self.stop('Questions are headed "Decision needed:" in every reply.'))

    def test_a_turn_is_held_once(self):
        self.assertPasses(self.stop(self.QUESTION, stop_hook_active=True))

    # Lines that can't be read, or hold something unexpected, are passed over; a missing log holds no load.
    def test_damaged_logs(self):
        damaged = ["{half a li", "[]", "3", '{"type": "user", "message": null}', '{"message": {"content": ["text"]}}']
        self.assertHeld(self.stop(self.QUESTION, damaged))
        self.assertPasses(self.stop(self.QUESTION, damaged + [self.LOADED]))
        self.assertHeld(self.stop(self.QUESTION, None))


# Mistakes awaiting the user's answer, told at a session's start to both Claude and the user.
class SessionStart(unittest.TestCase):
    def test_waiting_mistakes_are_told(self):
        told = claude_hooks.session_start_message(["docs/MISTAKES.md:9, count 3: A", "docs/MISTAKES.md:12, count 5: B"])
        self.assertIn("docs/MISTAKES.md:9, count 3: A", told)
        self.assertIn("docs/MISTAKES.md:12, count 5: B", told)
        self.assertIn("Decision needed: mistake at", told)

    def test_nothing_waiting_says_nothing(self):
        self.assertIsNone(claude_hooks.session_start_message([]))


# The session-start hook whole, on a repo with its own mistakes table.
class SessionStartHook(unittest.TestCase):
    def start(self, last_cell):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for path in ["tools/hooks/claude_hooks.py", "tools/docs_check.py"]:
                (root / path).parent.mkdir(parents=True, exist_ok=True)
                (root / path).write_bytes((claude_hooks.REPO_ROOT / path).read_bytes())
            (root / "docs").mkdir()
            (root / "docs/MISTAKES.md").write_text(
                f"| Mistake | Count | Last | Prevents |\n|---|---|---|---|\n| Left running | 3 | Dec 1 | {last_cell} |\n",
                encoding="utf-8")
            result = subprocess.run([sys.executable, "-I", str(root / "tools/hooks/claude_hooks.py"), "session-start"],
                                    input='{"source": "startup"}', capture_output=True, text=True, timeout=60,
                                    cwd=root / "docs")
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_a_waiting_mistake_reaches_both(self):
        told = self.start("a rule")
        self.assertIn("Left running", told)
        output = json.loads(told)
        self.assertIn("Left running", output.get("systemMessage", ""))
        self.assertEqual(output["hookSpecificOutput"]["hookEventName"], "SessionStart")
        self.assertIn("Left running", output["hookSpecificOutput"]["additionalContext"])

    def test_an_answered_one_is_silent(self):
        self.assertEqual(self.start("at 3 the user approved").strip(), "")


# Every check the settings run exists in the script, at the event it is written for.
class Registered(unittest.TestCase):
    def test_settings(self):
        settings = json.loads((claude_hooks.REPO_ROOT / ".claude/settings.json").read_text(encoding="utf-8"))
        registered = {(event, hook["command"].rsplit(" ", 1)[-1]) for event, groups in settings["hooks"].items()
                      for group in groups for hook in group["hooks"] if "claude_hooks.py" in hook["command"]}
        self.assertIn(("Stop", "decisions"), registered)
        self.assertIn(("SessionStart", "session-start"), registered)
        self.assertEqual({check for _, check in registered}, set(claude_hooks.CHECKS))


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


# A repo of its own holding a copy of the script, on a branch `feature` off `main`, for the checks that ask git.
class OwnRepo(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve() / "repo"
        shutil.copytree(start_repo().name, self.root)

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
        result = self.run_copy("edits", {"file_path": str(self.root / path)})
        self.assertEqual(result.returncode, 2 if refused else 0, result.stderr)
        return result.stderr

    def assertCommit(self, message, refused):
        result = self.run_copy("commands", {"command": f'git add -A && git commit -m "{message}"'})
        self.assertEqual(result.returncode, 2 if refused else 0, result.stderr)
        return result.stderr


# The repo each of those tests starts from, built once and copied: building one takes 8 git calls, about ten times a
# copy's time. Its folder goes when the tests' process ends.
@functools.cache
def start_repo():
    folder = tempfile.TemporaryDirectory()
    made = OwnRepo()
    made.root = Path(folder.name).resolve()
    made.git("init", "-q", "-b", "main")
    made.git("config", "user.name", "Test")
    made.git("config", "user.email", "test@example.com")
    made.git("config", "core.autocrlf", "false")
    made.write("tools/hooks/claude_hooks.py", SCRIPT.read_text(encoding="utf-8"))
    made.write("src/a.cpp", "int a;")
    made.write("tests/a_test.cpp", "// a")
    made.commit("start")
    made.git("checkout", "-q", "-b", "feature")
    return folder


# What one test does to its repo reaches no other test's.
class RepoCopies(OwnRepo):
    def test_a_repo_is_not_shared(self):
        self.write("src/a.cpp", "int changed;")
        self.commit("changed")
        other = OwnRepo()
        self.addCleanup(other.doCleanups)
        other.setUp()
        self.assertEqual((other.root / "src/a.cpp").read_text(encoding="utf-8"), "int a;")
        self.assertEqual(self.said(other, "log", "--all", "--format=%s"), "start")
        self.assertEqual(self.said(other, "branch", "--show-current"), "feature")
        self.assertEqual(self.said(other, "status", "--porcelain"), "")

    def test_it_is_built_once(self):
        self.assertIs(start_repo(), start_repo())

    def said(self, repo, *arguments):
        return subprocess.run(["git", "-C", str(repo.root), *arguments], check=True, capture_output=True,
                              text=True).stdout.strip()


# Tests before code (CLAUDE.md rule 3).
class TestsFirst(OwnRepo):
    # Code, existing or new, is refused on a fresh branch; everything else is let through.
    def test_code_refused_without_a_test(self):
        reason = self.assertEdit("src/a.cpp", refused=True)
        self.assertIn("git config branch.feature.noNewTests", reason)
        self.assertEdit("src/new.cpp", refused=True)
        self.assertEdit("tests/a_test.cpp", refused=False)
        self.assertEdit("ROADMAP.md", refused=False)

    def test_files_outside_the_repo_are_let_through(self):
        with tempfile.TemporaryDirectory() as other:
            result = self.run_copy("edits", {"file_path": str(Path(other) / "src" / "a.cpp")})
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
        self.write("ROADMAP.md", "ticked")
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


# A code commit brings its roadmap line (CLAUDE.md rule 2). Each test changes a test file too where it changes code, so
# only the roadmap can refuse it.
class RoadmapLine(OwnRepo):
    def change_code(self, path="src/a.cpp"):
        self.write("tests/a_test.cpp", f"// for {path}")
        self.write(path, "int b;")

    def test_code_alone_is_refused(self):
        self.change_code()
        reason = self.assertCommit("b", refused=True)
        self.assertIn("ROADMAP.md", reason)
        self.assertIn("src/a.cpp", reason)
        self.assertIn("No roadmap line:", reason)

    def test_code_with_the_roadmap_passes(self):
        self.change_code()
        self.write("ROADMAP.md", "ticked")
        self.assertCommit("b", refused=False)

    # A roadmap change already committed is an earlier step's: each code commit brings its own.
    def test_an_earlier_roadmap_commit_does_not_count(self):
        self.write("ROADMAP.md", "planned")
        self.commit("plan")
        self.change_code()
        self.assertIn("ROADMAP.md", self.assertCommit("b", refused=True))

    def test_another_roadmap_file_does_not_count(self):
        self.change_code()
        self.write("docs/ROADMAP.md", "other")
        self.assertCommit("b", refused=True)

    def test_a_reason_passes(self):
        self.change_code()
        self.assertCommit("b. No roadmap line: a fix after the user's look", refused=False)

    # A message given as a heredoc holds its reason too.
    def test_a_reason_in_a_heredoc_passes(self):
        self.change_code()
        line = "git commit -a -F - <<'END'\nb\n\nNo roadmap line: a typo\nEND"
        result = self.run_copy("commands", {"command": line})
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_an_empty_reason_is_none(self):
        self.change_code()
        for message in ["b. No roadmap line:", "b. No roadmap line: ", "b. No roadmap line: <why>",
                        "b. No roadmap line:\nmore"]:
            self.assertIn("ROADMAP.md", self.assertCommit(message, refused=True))

    def test_commits_without_code_pass(self):
        self.write("tests/a_test.cpp", "// changed")
        self.write("README.md", "docs")
        self.assertCommit("tests and docs", refused=False)

    # Each merged commit brought its line already.
    def test_finishing_a_merge_passes(self):
        self.write("src/a.cpp", "int ours;")
        self.commit("ours")
        self.git("checkout", "-q", "main")
        self.write("src/a.cpp", "int theirs;")
        self.commit("theirs")
        self.git("checkout", "-q", "feature")
        subprocess.run(["git", "-C", str(self.root), "merge", "main"], capture_output=True)
        self.change_code()
        self.assertCommit("Merge main", refused=False)


# The refusals that ask git, and the save before work is thrown away.
class RefusedCommands(OwnRepo):
    def run_line(self, line):
        return self.run_copy("commands", {"command": line})

    def assertLine(self, line, refused):
        result = self.run_line(line)
        self.assertEqual(result.returncode, 2 if refused else 0, line + ": " + result.stderr)
        return result.stderr

    def saves(self):
        listed = subprocess.run(["git", "-C", str(self.root), "for-each-ref", "--format=%(refname)", "refs/discarded"],
                                check=True, capture_output=True, text=True).stdout
        return listed.split()

    def bring_back(self, *arguments):
        return subprocess.run([sys.executable, "-I", str(self.root / "tools/hooks/claude_hooks.py"), "bring-back", *arguments],
                              capture_output=True, text=True, timeout=60, cwd=self.root / "src")

    def status(self):
        return subprocess.run(["git", "-C", str(self.root), "status", "--porcelain"], check=True, capture_output=True,
                              text=True).stdout

    def test_each_refusal_reaches_the_hook(self):
        self.assertLine("sed -i s/a/b/ src/a.cpp", refused=True)
        self.assertLine("git checkout main && git commit -m x", refused=True)
        self.assertLine("git push origin feature", refused=False)
        self.write("ROADMAP.md", "new")
        self.assertIn("ROADMAP.md", self.assertLine("git push origin feature", refused=True))
        self.assertLine("git stash && git stash pop", refused=True)
        self.git("checkout", "-q", "main")
        self.assertLine('git add -A && git commit -m "docs"', refused=True)
        self.assertLine('git checkout -b docs && git add -A && git commit -m "docs"', refused=False)

    # Code committed on a branch made in the line still needs its test, and its reason is that branch's.
    def test_tests_first_on_a_branch_made_in_the_line(self):
        self.git("checkout", "-q", "main")
        self.write("src/a.cpp", "int b;")
        self.write("ROADMAP.md", "ticked")
        self.assertIn("branch.x.noNewTests", self.assertLine("git checkout -b x && git commit -am b", refused=True))
        self.write("tests/a_test.cpp", "// changed")
        self.assertLine("git checkout -b x && git commit -am b", refused=False)

    # What comes back is byte for byte what was there, whatever its line endings, a new file and a staged one too;
    # saving changes neither the files nor what is staged.
    def test_saved_work_comes_back(self):
        self.git("config", "core.autocrlf", "true")
        self.write(".gitattributes", "* text=auto")
        self.commit("attributes")
        contents = {"src/a.cpp": b"int crlf;\r\nint b;\r\n", "tests/a_test.cpp": b"// lf\n// b\n",
                    "src/mixed.cpp": b"a\r\nb\nc\r\n", "src/new folder/\u00e6.bin": bytes(range(256))}
        for path, data in contents.items():
            (self.root / path).parent.mkdir(parents=True, exist_ok=True)
            (self.root / path).write_bytes(data)
        self.git("add", "src/mixed.cpp")
        before = self.status()
        result = self.run_line("git checkout -- src/a.cpp")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.status(), before)
        [save] = self.saves()
        told = json.loads(result.stdout)["hookSpecificOutput"]["additionalContext"]
        self.assertIn(save, told)
        for path in contents:
            self.assertIn(path, told)
        for path in contents:
            (self.root / path).unlink()
        self.assertEqual(self.bring_back(save, "src/a.cpp").returncode, 0)
        self.assertEqual((self.root / "src/a.cpp").read_bytes(), contents["src/a.cpp"])
        self.assertFalse((self.root / "src/mixed.cpp").exists())
        self.assertEqual(self.bring_back(save).returncode, 0)
        for path, data in contents.items():
            self.assertEqual((self.root / path).read_bytes(), data, path)

    # Bringing back writes over files, so what they hold then is saved first.
    def test_bringing_back_saves_first(self):
        self.write("src/a.cpp", "int first;")
        self.run_line("git stash")
        [first] = self.saves()
        self.write("src/a.cpp", "int second;")
        self.assertEqual(self.bring_back(first).returncode, 0)
        self.assertEqual((self.root / "src/a.cpp").read_text(), "int first;")
        self.assertEqual(len(self.saves()), 2)
        [second] = [save for save in self.saves() if save != first]
        self.bring_back(second)
        self.assertEqual((self.root / "src/a.cpp").read_text(), "int second;")

    def test_bringing_back_what_is_not_there(self):
        self.write("src/a.cpp", "int b;")
        self.run_line("git stash")
        [save] = self.saves()
        self.assertNotEqual(self.bring_back("refs/discarded/none").returncode, 0)
        self.git("commit", "-q", "-a", "-m", "a branch is no save")
        self.assertNotEqual(self.bring_back("feature").returncode, 0)
        self.assertIn("src/no.cpp", self.bring_back(save, "src/no.cpp").stderr)

    # A save in the same second as another takes a name of its own.
    def test_saves_do_not_replace_each_other(self):
        taken = [time.strftime("refs/discarded/%Y%m%d-%H%M%S", time.localtime(time.time() + ahead)) for ahead in range(20)]
        for name in taken:
            self.git("update-ref", name, "HEAD")
        self.write("src/a.cpp", "int b;")
        self.run_line("git stash")
        self.assertEqual(len(self.saves()), len(taken) + 1)

    # Nothing uncommitted, nothing saved; a command refused or keeping the work saves nothing either.
    def test_no_needless_saves(self):
        self.assertEqual(self.run_line("git checkout -- src/a.cpp").stdout, "")
        self.write("src/a.cpp", "int b;")
        self.assertLine("git stash && ls", refused=True)
        self.assertLine("git checkout main", refused=False)
        self.assertEqual(self.saves(), [])

    # A stash dropped is work too.
    def test_dropped_stashes_are_saved(self):
        self.write("src/a.cpp", "int stashed;")
        self.git("stash")
        self.assertIn("refs/discarded/", self.run_line("git stash drop").stdout)
        [save] = self.saves()
        self.git("stash", "drop")
        self.assertEqual(self.bring_back(save).returncode, 0)
        self.assertEqual((self.root / "src/a.cpp").read_text(), "int stashed;")

    # A save that fails lets nothing be thrown away.
    def test_failed_save_refuses(self):
        self.write("src/a.cpp", "int b;")
        (self.root / ".git" / "refs" / "discarded").write_text("in the way")
        self.assertIn("save", self.assertLine("git checkout -- src/a.cpp", refused=True))

    # Saves older than 14 days go when a new one is made, by the time in their name: a stash's commit may be far older.
    def test_old_saves_go(self):
        names = {}
        for kind, days, ending in [("old", 15, ""), ("old stash", 15, "-stash"), ("recent", 13, ""), ("recent stash", 13, "-stash")]:
            stamp = time.strftime("%Y%m%d-%H%M%S", time.localtime(time.time() - days * 86400))
            names[kind] = f"refs/discarded/{stamp}{ending}"
            self.git("update-ref", names[kind], "HEAD")
        self.write("src/a.cpp", "int b;")
        self.run_line("git stash")
        saves = self.saves()
        self.assertEqual([kind for kind in names if names[kind] in saves], ["recent", "recent stash"])
        self.assertEqual(len(saves), 3)



if __name__ == "__main__":
    unittest.main(verbosity=1)
