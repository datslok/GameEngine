"""Checks Claude Code runs around Claude's tool calls, enforcing CLAUDE.md's hard rules a script can check.

Registered in .claude/settings.json; how each works: docs/architecture/build.md ("Claude Code hooks"); tested by
tools/hooks/test_claude_hooks.py.
Usage: python -I tools/hooks/claude_hooks.py <check>, with the hook event as JSON on stdin.
  commands      PreToolUse, Bash and PowerShell: forbidden flags, sed -i on the repo's files, commits on main,
                merging or pushing with files uncommitted, slow commands outside the progress window, costly runs; saves uncommitted work before a command
                throws it away; before a commit, code without a changed test or without ROADMAP.md, and a reminder
                naming facts (names, numbers, links) gone from every doc
  edits         PreToolUse, Edit and Write: code before a test has changed since the branch's last code commit;
                forbidden flags written into a build file
  line-endings  PostToolUse, Edit and Write: bare LF in the CRLF folders turned into CRLF
  games         Stop: Claude's own game copies (--port 47620) still running
  decisions     Stop: a question for the user asked with the plan-change skill never loaded this session
  session-start SessionStart: tells Claude and the user of mistakes whose fix waits for the user's answer
Exit 2 blocks the call and shows stderr to Claude; a costly run prints a permission question instead.

Run by hand, to get back work a command threw away (every file of the save, or those named):
  python -I tools/hooks/claude_hooks.py bring-back refs/discarded/<time> [file ...]
"""

import json
import os
import re
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]

# Make targets and executable flags that take minutes or need the GPU: run only when the user asks (golden skill).
COSTLY_TARGET = re.compile(r"(golden|gputest|test-slow|test-parked|yardstick)")
COSTLY_FLAG = re.compile(r"--(slow|parked|golden-check|golden-save|cloth-yardstick)")

# Programs that take those flags: the engine's executables and the visible test runner.
TAKES_COSTLY_FLAGS = re.compile(r"(tests|game)\.exe$|visible_tests\.ps1$")

# A heredoc's body (the text a script feeds a program), from its << to its closing word; the rest of its first line
# (group 2) still runs.
HEREDOC = re.compile(r"<<-?\s*['\"]?(\w+)['\"]?([^\n]*)\n(?:.*?\n)?\s*\1[ \t]*(?=\n|$)", re.DOTALL)

# Text that runs nothing: PowerShell's here-strings, quoted text (group 1 or 2 holds what is inside), comments.
QUOTED_OR_COMMENT = re.compile(r"@(?P<mark>['\"])\n(?P<here>.*?)\n(?P=mark)@|\"(?P<double>[^\"]*)\"|'(?P<single>[^']*)'|"
                               r"(?<![^\s;&|(])#[^\n]*", re.DOTALL)

# Where one command ends and the next starts; captured, since && (the next runs only if this one worked) matters. An
# escaped bracket or semicolon is an argument (find's), and the & of 2>&1 ends nothing.
COMMAND_BREAK = re.compile(r"(&&|\|\||(?<!\\)[;()]|\||\n|(?<![<>&])&(?![&>\d]))")

# A line broken inside a command: bash's backslash, PowerShell's backtick.
LINE_CONTINUED = re.compile(r"[\\`]\n")

# Words before a command's program: shell keywords, programs that run another, bash's VAR=value.
BEFORE_PROGRAM = re.compile(r"^(!|\{|do|then|else|elif|if|while|until|time|nohup|env|command|sudo|exec|\w+=.*)$")

CHANGES_FOLDER = {"cd", "set-location", "pushd"}

# git options that take the next word as their value.
GIT_OPTIONS_WITH_VALUE = {"-C", "-c", "--git-dir", "--work-tree"}

# git's ways to make a branch and switch to it, by subcommand: the branch's name is the word after the option.
MAKES_BRANCH = {"checkout": {"-b", "-B", "--orphan"}, "switch": {"-c", "-C", "--create", "--force-create", "--orphan"}}

# git subcommands that put a commit on the branch; a merge has its own rule.
COMMITS = {"commit", "cherry-pick", "revert", "am"}

# sed's options for changing files in place, alone or among its one-letter options.
SED_IN_PLACE = re.compile(r"-[nErsuz]*i.*|--in-place(=.*)?")

# Where work about to be thrown away is saved, a commit each, and how long it stays.
SAVES = "refs/discarded/"
SAVES_KEPT_DAYS = 14
SAVE_TIME = "%Y%m%d-%H%M%S"

# Flags that break the tests: -DNDEBUG removes the asserts, -ffast-math changes floating-point results, and -Ofast
# turns -ffast-math on.
FORBIDDEN_FLAG = re.compile(r"-D\s*NDEBUG\b|-ffast-math\b|-Ofast\b")

# What builds: these programs, and a command setting a flags variable for one after it. Only there is a forbidden flag
# a problem; naming one (a search, a commit message) is fine.
BUILDERS = {"cmake", "ninja", "make", "mingw32-make", "g++", "gcc", "c++", "cc", "clang++", "clang"}
SETS_FLAGS = re.compile(r"(export\s+|\$env:)?\w*FLAGS\s*\+?=")

# What asks a builder something and builds nothing. cmake builds only with --build.
ASKS_MAKE = re.compile(r"-\w*n\w*|-[vh]|--(just-print|dry-run|recon|version|help)")
ASKS = {"make": ASKS_MAKE, "mingw32-make": ASKS_MAKE, "ninja": re.compile(r"-[nth]|--(version|help)")}
ASKS_COMPILER = re.compile(r"--version|--help.*|-###|-dump.+|-print-.+")

# The engine's test programs, the Python files that run tests, and make's names that start the game.
TEST_PROGRAMS = {"tests", "gputests"}
PYTHON_TESTS = re.compile(r"(^|[/\\])(python_tests|cpp_tests|plant_bugs|test_\w+)\.py$")
STARTS_GAME = {"run", "run-release"}

# What shows in the progress window: its starter, and the suite's script, which uses it.
STARTER = "tools/run.py"
SUITE_SCRIPT = re.compile(r"(^|[/\\])visible_tests\.ps1$")

# A redirection: with its file or stream (2>&1, >log.txt), or with its file in the next word.
REDIRECTION = re.compile(r"[\d*&]?>>?(?P<target>.*)")

# Files that say how to build: the makefile, and CMake's lists, modules and presets. CMake defines a macro by its bare
# name (target_compile_definitions(engine PRIVATE NDEBUG)); the presets are JSON, which has no comments.
BUILD_FILE = re.compile(r"makefile|cmakelists\.txt|cmake(user)?presets\.json|.+\.cmake", re.IGNORECASE)
BARE_NDEBUG = re.compile(r"\bNDEBUG\b")

# Shells, and their options whose next words are commands to run.
SHELLS = {"bash", "sh", "powershell", "pwsh"}
SHELL_COMMAND_OPTIONS = {"-c", "-lc", "-command"}

# Folders whose files are CRLF (CLAUDE.md rule 10); root files such as README.md keep their own endings.
CRLF_FOLDERS = ["src", "tests", "assets/shaders", "tools"]

# Git's own hooks inside them stay LF: sh reads a carriage return as part of the command.
LF_FOLDER = "tools/githooks/"

# A doc's facts a script can see (CLAUDE.md, "Compact, never lose meaning"): backticked names, links, and numbers that
# say something (a decimal, two digits or more, or a unit), each with its unit. Bare one-digit numbers are left out:
# they are in every doc, so one vanishing says nothing.
BACKTICKED = re.compile(r"`([^`\n]+)`")
LINK = re.compile(r"\]\(([^)\s]+)\)|https?://[^\s)>\]]+")
NUMBER = re.compile(r"(?<![\w.])(\d+(?:\.\d+)?)\s?(%|[kKMG]?B\b|ms\b|m/s\b|Hz\b|km\b|cm\b|mm\b|m\b|s\b|px\b|degrees\b)?")

# The most vanished facts the reminder names, so a big rewrite stays readable.
MOST_VANISHED = 30

# Code a test comes before (CLAUDE.md rule 3), by its folder; tools' Python is told from its tests by name.
SOURCE_CODE = re.compile(r"src/.+\.(cpp|h)$|assets/shaders/.+\.(glsl|vert|frag|comp|mesh)$")
TOOL_CODE = re.compile(r"tools/.+\.py$")
TEST_CODE = re.compile(r"tests/.+\.(cpp|h)$|tools/(.+/)?test_[^/]+\.py$")

# What a commit message says, with the reason, when its code changes nothing a test could see.
NO_NEW_TESTS = "No new tests:"

# What a commit message says, with the reason, when its code belongs to no roadmap line. A reason starts with a letter or
# digit, so a closing quote or a copied "<why>" is none.
NO_ROADMAP_LINE = "No roadmap line:"
NO_ROADMAP_REASON = re.compile(re.escape(NO_ROADMAP_LINE) + r"[ \t]*\w")

# The most files a refusal names.
MOST_FILES_NAMED = 5

# Claude's own game copies always carry this port (drive-game skill); the user's copies never do.
CLAUDE_GAME_PORT = re.compile(r"--port\s+47620\b")


# A reply's question for the user: this opens a line (CLAUDE.md, "Working with the user"), after Markdown's marks at
# most, so a sentence naming the heading is none.
DECISION_HEADING = re.compile(r"^[ \t>#*_]*Decision needed:", re.MULTILINE)

# How the session's log holds a skill's command typed by the user.
TYPED_PLAN_CHANGE = "<command-name>/plan-change</command-name>"


# One program a command line runs, or a flags variable set on its own (no program, no words). words: its words, each
# quoted text one word without its quotes; text: as typed; after_success: joined to the command before by &&, so it runs
# only if that one worked; outside: a cd before it, joined by &&, left the repo; in_window: run through the progress window's
# starter.
@dataclass
class Command:
    program: str
    words: list
    text: str
    after_success: bool
    outside: bool
    in_window: bool


# A program's name from how it is called: no folder, no .exe, lower case.
def program_name(word):
    name = word.replace("\\", "/").rsplit("/", 1)[-1].lower()
    return name[:-4] if name.endswith(".exe") else name


# Takes what stands before a command's program off its words: BEFORE_PROGRAM, PowerShell's `$x =`, `timeout 60`,
# `nice -n 10` and the progress window's starter (tools/run.py ... --). Also gives whether that was there.
def strip_before_program(words):
    in_window = False
    while words:
        if BEFORE_PROGRAM.match(words[0]):
            words = words[1:]
        elif len(words) > 1 and words[0].startswith("$") and words[1] == "=":
            words = words[2:]
        elif program_name(words[0]) in ("timeout", "nice"):
            words = words[1:]
            while words and re.match(r"-?\d|-", words[0]):
                words = words[1:]
        elif "--" in words and any(word.replace("\\", "/").endswith(STARTER) for word in words[:words.index("--")]):
            words = words[words.index("--") + 1:]
            in_window = True
        else:
            break
    return words, in_window


# The programs a command line runs, heredoc bodies and comments left out. Quoted text is hidden behind a mark while
# the line is split, so a message holding "; git push" starts no command, and put back in the words after.
def commands_run(line):
    quoted = []

    def hide(match):
        if match.group(0).startswith("#"):
            return ""
        inside = next(text for text in match.group("here", "double", "single") if text is not None)
        quoted.append((match.group(0), inside))
        return f"\x00{len(quoted) - 1}\x00"

    def put_back(text, quotes):
        return re.sub(r"\x00(\d+)\x00", lambda match: quoted[int(match.group(1))][0 if quotes else 1], text)

    hidden = QUOTED_OR_COMMENT.sub(hide, HEREDOC.sub(r"\2\n", line))
    pieces = COMMAND_BREAK.split(LINE_CONTINUED.sub(" ", hidden))  # command, break, command, break, ...
    commands = []
    joined = outside = False
    for index in range(0, len(pieces), 2):
        if index > 0:
            # A line break right after && still joins.
            joined = pieces[index - 1] == "&&" or (joined and pieces[index - 1] == "\n" and not pieces[index - 2].strip())
        words, in_window = strip_before_program([put_back(word, quotes=False) for word in pieces[index].split()])
        text = put_back(pieces[index], quotes=True).strip()
        if not words and not SETS_FLAGS.match(text):
            continue
        outside = outside and joined
        command = Command(program_name(words[0]) if words else "", words, text, joined, outside, in_window)
        commands.append(command)
        if command.program in CHANGES_FOLDER and len(words) > 1:
            outside = not in_repo(words[-1])
    return commands


# Whether a path is the repo's: relative, or absolute under its root (C:/x or Git Bash's /c/x).
def in_repo(path):
    path = path.replace("\\", "/").lower()
    drive = re.match(r"/([a-z])(/|$)", path)
    if drive is not None:
        path = f"{drive.group(1)}:/{path[3:]}"
    if not re.match(r"[a-z]:/|/|~", path):
        return True
    root = REPO_ROOT.as_posix().lower()
    return path.rstrip("/") == root or path.startswith(root + "/")


# A git command's subcommand and the words after it, or None when it isn't git or works on another repo.
def git_subcommand(command):
    if command.program != "git" or command.outside:
        return None
    words = command.words[1:]
    while words and words[0].startswith("-"):
        if words[0] == "-C" and len(words) > 1 and not in_repo(words[1]):
            return None
        words = words[2:] if words[0] in GIT_OPTIONS_WITH_VALUE else words[1:]
    return (words[0], words[1:]) if words else None


# The git commands a line runs on this repo, as (command, subcommand, the words after it).
def git_commands(line):
    found = [(command, git_subcommand(command)) for command in commands_run(line)]
    return [(command, *subcommand) for command, subcommand in found if subcommand is not None]


# The branch a git command makes and switches to, or None.
def made_branch(name, words):
    for index, word in enumerate(words[:-1]):
        if word in MAKES_BRANCH.get(name, ()):
            return words[index + 1]
    return None


# The branch a git command switches to, or None; `branches` are those there are.
def switched_to(name, words, branches):
    if name not in MAKES_BRANCH:
        return None
    made = made_branch(name, words)
    named = [word for word in words if not word.startswith("-")]
    return made or (named[0] if len(named) == 1 and named[0] in branches else None)


# git_commands, each with the set of branches it may run on. The hook runs before the line, so it starts from the one
# checked out now. A switch counts surely only through a chain of &&; after any other break it may have failed, so
# every branch met so far is possible.
def git_commands_on_branches(line, branch, branches):
    met = {branch}
    possible = {branch}
    found = []
    for command in commands_run(line):
        if not command.after_success:
            possible = set(met)
        name, words = git_subcommand(command) or (None, [])
        if name is None:
            continue
        found.append((command, name, words, possible))
        target = switched_to(name, words, branches)
        if target is not None:
            met.add(target)
            possible = {target}
    return found


# Why a command needs the user's go first, or None for a routine command.
def costly_run(line):
    for command in commands_run(line):
        words = command.words
        if command.program == "make":
            costly = [word for word in words[1:] if COSTLY_TARGET.match(word)]
        elif command.program == "gputests":
            costly = [command.program]
        elif any(TAKES_COSTLY_FLAGS.search(word) for word in words[:3]):
            costly = [word for word in words[1:] if COSTLY_FLAG.match(word)]
        else:
            costly = []
        if costly:
            return f"'{command.text}' runs slow, GPU or golden tests: the user asks for these themselves."
    return None


# Why a line must not run, or None: sed changing the repo's files in place. It turned CRLF files into LF twice
# (docs/MISTAKES_FIXED.md), and says nothing when its text isn't found. Files xargs feeds it have no name here, so
# they count as the repo's.
def sed_in_place(line):
    for command in commands_run(line):
        words = command.words
        fed = None
        if command.program in ("xargs", "find"):
            fed = words[1:]
            words = words[next((index for index, word in enumerate(words) if program_name(word) == "sed"), len(words)):]
        elif command.program != "sed":
            continue
        options = words[1:]
        if command.outside or not any(SED_IN_PLACE.fullmatch(word) for word in options):
            continue
        if command.program == "find":
            files = [word for index, word in enumerate(fed) if not any(earlier.startswith("-") for earlier in fed[:index + 1])]
        elif command.program == "xargs":
            files = ["fed by xargs"]
        else:
            files = [word for word in options if not word.startswith("-")]
            if not any(word.startswith(("-e", "-f", "--expression", "--file")) for word in options):
                files = files[1:]  # the first is sed's script
        if any(in_repo(file) for file in files) or not files:
            return ("sed -i turns CRLF files into LF and is silent when its text isn't found: change the repo's files "
                    "with Edit. A file elsewhere is named by its full path.")
    return None


# The line a shell is given to run as text (bash -c "..."), or None when the command is no such shell.
def line_in_shell(command):
    if command.program not in SHELLS:
        return None
    for index, word in enumerate(command.words):
        if word.lower() in SHELL_COMMAND_OPTIONS:
            return " ".join(command.words[index + 1:])
    return None


# Why a line must not run, or None: a build with a flag that breaks the tests, also one inside another shell.
def forbidden_flags(line):
    for command in commands_run(line):
        flag = FORBIDDEN_FLAG.search(command.text)
        if flag is not None and (command.program in BUILDERS or SETS_FLAGS.match(command.text)):
            return f"{flag.group(0)} is never used here (CLAUDE.md rule 3): the tests rely on assert and exact floating point."
        inner = line_in_shell(command)
        problem = forbidden_flags(inner) if inner else None
        if problem is not None:
            return problem
    return None


# Whether a command builds or tests: a builder not just asked something, a test program, a Python test.
def builds_or_tests(command):
    program, words = command.program, command.words[1:]
    if program == "cmake":
        return "--build" in words
    if program in BUILDERS:
        return not any(ASKS.get(program, ASKS_COMPILER).fullmatch(word) for word in words)
    return program in TEST_PROGRAMS or (program.startswith("python") and any(PYTHON_TESTS.search(word) for word in words))


# A command's words as a line to type, without its redirections.
def without_redirections(words):
    kept, skip = [], False
    for word in words:
        redirection = REDIRECTION.fullmatch(word)
        if redirection is not None:
            skip = not redirection.group("target")
        elif skip:
            skip = False
        else:
            kept.append(f'"{word}"' if re.search(r"\s", word) else word)
    return " ".join(kept)


# Why a line must not run, or None: a build or a test, or in the background anything but the game, outside the progress
# window (docs/architecture/progress-window.md), where the user can't see it and it takes every core from their calls
# and games; or make run, which would start the game at a build's low priority.
def outside_the_window(line, background):
    commands = [command for command in commands_run(line) if not command.outside]
    for command in commands:
        if command.program in ("make", "mingw32-make") and STARTS_GAME.intersection(command.words):
            return ("make run builds and starts the game in one: build through tools/run.py, then start game.exe by itself, "
                    "at normal priority (drive-game skill).")
        if command.in_window:
            continue
        if builds_or_tests(command):
            timed = " --normal-priority" if any("yardstick" in word for word in command.words) else ""
            return (f"'{command.text}' builds or tests outside the progress window, unseen by the user and at normal priority. "
                    f"Run instead:\n  python -I {STARTER} --name \"...\"{timed} -- {without_redirections(command.words)}")
        inner = line_in_shell(command)
        problem = outside_the_window(inner, False) if inner else None
        if problem is not None:
            return problem
    seen = any(command.in_window or command.program == "game" or any(SUITE_SCRIPT.search(word) for word in command.words)
               for command in commands)
    if background and commands and not seen:
        return (f"A background command runs through the progress window, so the user sees it: python -I {STARTER} "
                "--name \"...\" -- <command>, with --normal-priority if it measures time. Waiting for something needs no command: a finished one says so.")
    return None


# Why a build file's text must not be written, or None: a forbidden flag outside a comment.
def forbidden_flags_in_build_file(path, text):
    name = Path(path).name
    if not BUILD_FILE.fullmatch(name):
        return None
    for line in text.splitlines():
        code = line if name.lower().endswith(".json") else line.split("#", 1)[0]
        flag = FORBIDDEN_FLAG.search(code) or BARE_NDEBUG.search(code)
        if flag is not None:
            return f"{flag.group(0)} in {name} is never allowed (CLAUDE.md rule 3)."
    return None


# Why a line breaks the branch flow (CLAUDE.md rule 9), or None: on main the only commit is the one finishing a merge,
# and a merge keeps its branch in the history.
def main_branch_problem(line, branch, merging, branches):
    for command, name, words, possible in git_commands_on_branches(line, branch, branches):
        if "main" not in possible or ends_begun(words):
            continue
        if name in COMMITS and not merging:
            return (f"'{command.text}' would commit straight onto main: make a branch, commit there, merge with --no-ff "
                    f"(CLAUDE.md rule 9). In one line, join them with && (git checkout -b x && git commit ...).")
        if name == "merge" and "--no-ff" not in words:
            return "Merges into main use --no-ff (CLAUDE.md rule 9)."
    return None


# Whether a merge's words (or a cherry-pick's) stop or finish one already begun.
def ends_begun(words):
    return any(word in ("--abort", "--continue", "--quit") for word in words)


# Why a line must not merge or push, or None: files are uncommitted, so a commit before it failed or was forgotten and
# its work would be left out. A commit earlier in the line counts only through a chain of &&.
def uncommitted_problem(line, changed):
    if not changed:
        return None
    committed = False
    for command in commands_run(line):
        committed = committed and command.after_success
        name, words = git_subcommand(command) or (None, [])
        committed = committed or name == "commit"
        merges = name == "merge" and not ends_begun(words)
        pushes = name == "push" and not any(word in ("--delete", "-d") for word in words)
        if (merges or pushes) and not committed:
            return (f"'{command.text}' while files are uncommitted ({', '.join(changed[:MOST_FILES_NAMED])}): did a "
                    f"commit fail? Commit them first and see it succeed; if they are the user's own, ask.")
    return None


# Whether one of a command's one-letter options is among `letters` (-SW holds S and W).
def has_letter(words, letters):
    return any(re.match(r"-[a-zA-Z]", word) and set(word[1:]) & set(letters) for word in words)


# Whether a git command throws away work git hasn't kept. is_commit tells a branch or commit from a file: a checkout
# naming anything else puts files back.
def discards_work(name, words, is_commit):
    if name == "checkout":
        if "--" in words or "--force" in words or has_letter(words, "f"):
            return True
        named = [word for word in words if not word.startswith("-")]
        return made_branch(name, words) is None and any(not is_commit(word) for word in named)
    if name == "switch":
        return "--force" in words or "--discard-changes" in words or has_letter(words, "f")
    if name == "restore":
        only_staged = "--staged" in words or has_letter(words, "S")
        return not only_staged or "--worktree" in words or has_letter(words, "W")
    if name == "reset":
        return "--hard" in words or "--merge" in words
    if name == "clean":
        return "--dry-run" not in words and not has_letter(words, "n")
    return name == "stash" and words[:1] not in (["list"], ["show"])


# The commands of a line that throw work away.
def discarding_commands(line, is_commit):
    return [command for command, name, words in git_commands(line) if discards_work(name, words, is_commit)]


# Why a line that throws work away must not run, or None. The save is made before the line starts, so what the line
# itself wrote first would not be in it; and ignored files are in no save.
def discarding_problem(line, is_commit):
    discarding = discarding_commands(line, is_commit)
    if not discarding:
        return None
    for command, name, words in git_commands(line):
        if name == "clean" and has_letter(words, "xX") and command in discarding:
            return (f"'{command.text}' deletes ignored files too (settings.cfg, assets/forest/), which can't be saved: "
                    f"delete what must go by name.")
    if len([command for command in commands_run(line) if command.program not in CHANGES_FOLDER]) > 1:
        return (f"'{discarding[0].text}' throws work away: run it alone, as its own call, so the work is saved first "
                f"and the loss is seen.")
    return None


# Whether a path (from the repo's root, with forward slashes) is a test or a test's helper.
def is_test(path):
    return TEST_CODE.match(path) is not None


# Whether a path is code a test comes before.
def is_tested_code(path):
    return not is_test(path) and (SOURCE_CODE.match(path) or TOOL_CODE.match(path)) is not None


# What a branch has done since its last code commit. `commits` are (message, changed paths) of its own commits, newest
# first. Returns the paths changed after the last commit holding code: a test in one counts until the next.
def changed_since_code_commit(commits):
    changed = []
    for _, paths in commits:
        if any(is_tested_code(path) for path in paths):
            break
        changed.extend(paths)
    return changed


# Why code must not be written yet, or None (CLAUDE.md rule 3). `changed` holds what changed since the branch's last
# code commit, `reason` is the branch's noNewTests, `messages` are its commits' messages: one that names the reason
# has used it up, so each reason opens one commit.
def tests_first_problem(code, changed, branch, reason, messages):
    if not code or any(is_test(path) for path in changed):
        return None
    files = ", ".join(code[:MOST_FILES_NAMED])
    if branch == "main":
        return f"Code ({files}) before a test, on main: make a feature branch, then change a test first (CLAUDE.md rules 3, 9)."
    used = reason and any(f"{NO_NEW_TESTS} {reason}" in message for message in messages)
    if reason and not used:
        return None
    return (f"Code ({files}) before a test: none changed since this branch's last code commit. Write the step's test "
            f"and see it fail first (CLAUDE.md rule 3). Only for a change no test can see, give the reason: "
            f"git config branch.{branch}.noNewTests \"<why>\"" +
            (f" (\"{reason}\" is used up by an earlier commit)." if used else "."))


# Why a code commit must not be made while the branch has an unused reason, or None: the message must hold it, which
# also uses it up; left standing it would open the next step's code.
def unnamed_reason_problem(command, branch, reason, messages):
    if not reason or f"{NO_NEW_TESTS} {reason}" in command or any(f"{NO_NEW_TESTS} {reason}" in message for message in messages):
        return None
    return (f"This branch's code was opened without a test, so the commit message says \"{NO_NEW_TESTS} {reason}\". "
            f"If a test changed after all, drop the reason: git config --unset branch.{branch}.noNewTests")


# Why a commit must not leave the roadmap out, or None (CLAUDE.md rule 2: new work goes on it before its code, and each
# step's commit ticks or rewrites its line). `changed` holds the commit's paths, `line` its command, message included.
def roadmap_problem(changed, line):
    code = [path for path in changed if is_tested_code(path)]
    if not code or "ROADMAP.md" in changed or NO_ROADMAP_REASON.search(line):
        return None
    return (f"This commit changes code ({', '.join(code[:MOST_FILES_NAMED])}) but not ROADMAP.md: tick or rewrite the "
            f"step's line, or add one first (CLAUDE.md rule 2). Only for a small fix no line describes, give the reason "
            f"in the message: \"{NO_ROADMAP_LINE} <why>\".")


# The facts in a doc's text (BACKTICKED, LINK, NUMBER), each once, in the order first met; code blocks count too.
def doc_facts(text):
    facts = {}
    for match in BACKTICKED.finditer(text):
        facts.setdefault("`" + match.group(1) + "`", None)
    for match in LINK.finditer(text):
        facts.setdefault(match.group(1) or match.group(0).rstrip(".,;:"), None)  # a bare URL ends before its sentence's punctuation
    for match in NUMBER.finditer(BACKTICKED.sub(" ", text)):
        number, unit = match.group(1), match.group(2) or ""
        if unit or "." in number or len(number) >= 2:
            facts.setdefault(number + (" " + unit if unit else ""), None)
    return list(facts)


# Whether a doc records history (what was done, tried and planned) rather than how things are now.
def is_history(path):
    return path.startswith("docs/buildlog/") or path in ("docs/BUILDLOG.md", "ROADMAP.md")


# What vanished: (path, fact) for each fact a changed doc had before (old_docs: path to its last committed text) that
# no doc has now (new_docs: every doc's text now, by path). A fact moved to another doc, or kept in the same one, is
# not reported. History keeps only history's facts: a name the build log mentions does not stand in for its
# description dropped from an architecture file (moving one there on purpose is reported, a cheap false alarm).
def vanished_facts(old_docs, new_docs):
    kept_now = set()
    kept_in_history = set()
    for path, text in new_docs.items():
        (kept_in_history if is_history(path) else kept_now).update(doc_facts(text))
    vanished = []
    for path, text in old_docs.items():
        kept = kept_now | kept_in_history if is_history(path) else kept_now
        vanished.extend((path, fact) for fact in doc_facts(text) if fact not in kept)
    return vanished


# The reminder for what vanished, or None when nothing did.
def vanished_reminder(vanished):
    if not vanished:
        return None
    named = "; ".join(f"{path}: {fact}" for path, fact in vanished[:MOST_VANISHED])
    more = f" (and {len(vanished) - MOST_VANISHED} more)" if len(vanished) > MOST_VANISHED else ""
    return (f"Docs kept check: gone from every doc since HEAD: {named}{more}. Compact, never lose meaning (CLAUDE.md): "
            f"put back or move to its home what still holds; tell the user what was dropped and why.")


# Whether a file lives in one of the repo's CRLF folders.
def wants_crlf(path, root):
    try:
        relative = Path(path).resolve().relative_to(Path(root).resolve()).as_posix()
    except ValueError:
        return False
    return not relative.startswith(LF_FOLDER) and any(relative.startswith(folder + "/") for folder in CRLF_FOLDERS)


# The bytes with every bare LF made CRLF, or None when nothing changes or the file is binary.
def with_crlf(data):
    if b"\x00" in data:
        return None
    converted = re.sub(rb"(?<!\r)\n", b"\r\n", data)
    return None if converted == data else converted


# The process ids among (pid, command line) pairs that are Claude's own game copies.
def claudes_games(processes):
    return [pid for pid, line in processes if CLAUDE_GAME_PORT.search(line or "")]


# (pid, command line) of every running process with this executable name. tasklist first, since it is quick and
# almost always finds nothing; only then PowerShell, slower, for the command lines.
def processes_named(name):
    listed = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {name}", "/NH", "/FO", "CSV"], capture_output=True,
                            text=True).stdout
    if f'"{name.lower()}"' not in listed.lower():
        return []
    query = (f"Get-CimInstance Win32_Process -Filter \"name = '{name}'\" | "
             "ForEach-Object { \"$($_.ProcessId)`t$($_.CommandLine)\" }")
    output = subprocess.run(["powershell", "-NoProfile", "-Command", query], capture_output=True, text=True).stdout
    processes = []
    for line in output.splitlines():
        pid, _, command_line = line.partition("\t")
        if pid.strip().isdigit():
            processes.append((int(pid), command_line))
    return processes


# Runs git in the repo and returns its output, or "" when git fails.
def git(*arguments):
    # UTF-8 as the docs are, not the Windows code page.
    result = subprocess.run(["git", "-C", str(REPO_ROOT), *arguments], capture_output=True, encoding="utf-8", errors="replace")
    return result.stdout.strip() if result.returncode == 0 else ""


# The current branch's name.
def current_branch():
    return git("rev-parse", "--abbrev-ref", "HEAD")


# Whether a merge is being resolved.
def is_merging():
    return git("rev-parse", "-q", "--verify", "MERGE_HEAD") != ""


# Whether a word names a branch or commit.
def is_commit(word):
    return git("rev-parse", "-q", "--verify", word + "^{commit}") != ""


# The local branches' names.
def local_branches():
    return set(git("for-each-ref", "--format=%(refname:short)", "refs/heads").splitlines())


# Runs git in the repo and returns its output's bytes; raises CalledProcessError when git fails.
def git_bytes(*arguments, data=None, index=None):
    environment = dict(os.environ, GIT_INDEX_FILE=index) if index is not None else None
    return subprocess.run(["git", "-C", str(REPO_ROOT), *arguments], input=data, capture_output=True, check=True,
                          env=environment).stdout


# A free name for a save, by the time.
def save_name(ending=""):
    stamp = time.strftime(SAVE_TIME) + ending
    taken = git("for-each-ref", "--format=%(refname)", SAVES).splitlines()
    names = [SAVES + stamp] + [f"{SAVES}{stamp}-{count}" for count in range(2, len(taken) + 3)]
    return next(name for name in names if name not in taken)


# Saves every uncommitted and new file as a commit under SAVES, on no branch, and returns (its name, the files), or None
# with nothing to save. Bytes go in as they are, without git's line-ending conversion, so they come back the same; an
# index of its own leaves what is staged alone. Costs time by the files changed. Saves past their days go.
def save_work():
    files = [path for path in dict.fromkeys(uncommitted_paths()) if (REPO_ROOT / path).is_file()]
    if not files:
        return None
    blobs = git_bytes("hash-object", "-w", "--no-filters", "--stdin-paths",
                      data="".join(path + "\n" for path in files).encode("utf-8")).decode().split()
    entries = "".join(f"100644 {blob}\t{path}\0" for blob, path in zip(blobs, files, strict=True)).encode("utf-8")
    with tempfile.TemporaryDirectory() as folder:
        index = str(Path(folder) / "index")
        git_bytes("read-tree", "HEAD", index=index)
        git_bytes("update-index", "--add", "--replace", "-z", "--index-info", data=entries, index=index)
        tree = git_bytes("write-tree", index=index).decode().strip()
    commit = git_bytes("commit-tree", tree, "-p", "HEAD", "-m", "Work saved before a command threw it away").decode().strip()
    name = save_name()
    git_bytes("update-ref", name, commit)
    remove_old_saves()
    return name, files


# Saves every stash, which a dropped one would be lost from; returns the names.
def save_stashes():
    names = []
    for commit in git("stash", "list", "--format=%H").splitlines():
        names.append(save_name("-stash"))
        git_bytes("update-ref", names[-1], commit)
    remove_old_saves()
    return names


# Removes the saves past their days, by the time in their name: a stash's commit may be far older than its save.
def remove_old_saves():
    oldest = time.strftime(SAVE_TIME, time.localtime(time.time() - SAVES_KEPT_DAYS * 86400))
    for name in git("for-each-ref", "--format=%(refname)", SAVES).splitlines():
        if name.removeprefix(SAVES) < oldest:
            git("update-ref", "-d", name)


# Writes a save's files back (all it changed, or those named), what they hold now saved first. A stash went in through
# git's line-ending conversion, so it comes out through it.
def bring_back(arguments):
    if not arguments or not arguments[0].startswith(SAVES) or not is_commit(arguments[0]):
        sys.exit(f"bring-back {SAVES}<time> [file ...]; the saves: git for-each-ref {SAVES}")
    save, wanted = arguments[0], arguments[1:]
    how = ["--filters"] if "-stash" in save else ["blob"]
    held = {}
    for commit, before in [(save, save + "^1"), (save + "^3", None)]:  # a stash's third parent holds its new files
        if is_commit(commit):
            listed = (["diff", "--name-only", "--diff-filter=d", "-z", before, commit] if before else
                      ["ls-tree", "-r", "--name-only", "-z", commit])
            held.update({path: commit for path in git_bytes(*listed).decode("utf-8").split("\0") if path})
    missing = [path for path in wanted if path not in held]
    if missing:
        sys.exit(f"Not in {save}: {', '.join(missing)}. It holds: {', '.join(held)}")
    contents = {path: git_bytes("cat-file", *how, f"{held[path]}:{path}") for path in wanted or held}
    saved = save_work()
    for path, data in contents.items():
        (REPO_ROOT / path).parent.mkdir(parents=True, exist_ok=True)
        (REPO_ROOT / path).write_bytes(data)
    print(f"Back from {save}: {', '.join(contents)}." + (f" What was there before: {saved[0]}." if saved else ""))


# Saves what a line is about to throw away and tells Claude where; refuses the line when the save fails.
def save_before_discarding(line):
    discarding = [(name, words) for command, name, words in git_commands(line) if discards_work(name, words, is_commit)]
    if not discarding:
        return
    name, words = discarding[0]
    try:
        if name == "stash" and words[:1] in (["drop"], ["clear"]):
            names = save_stashes()
            told = f"Your stashes are saved first, as {', '.join(names)}." if names else None
        else:
            saved = save_work()
            told = (f"Uncommitted work is saved first, as {saved[0]}: {', '.join(saved[1])}. Check that only what was "
                    f"meant to go is gone." if saved else None)
    except (subprocess.CalledProcessError, OSError, ValueError) as error:
        detail = getattr(error, "stderr", None) or str(error).encode()
        block(f"The uncommitted work this throws away could not be saved, so it must not run: "
              f"{detail.decode('utf-8', 'replace').strip()}")
    if told is not None:
        told += f" To get files back: python -I tools/hooks/claude_hooks.py bring-back <save> [file ...]"
        print(json.dumps({"hookSpecificOutput": {"hookEventName": "PreToolUse", "additionalContext": told}}))


# Every path that differs from the last commit, new files included.
def uncommitted_paths():
    return (git("-c", "core.quotepath=off", "diff", "HEAD", "--name-only").splitlines() +
            git("-c", "core.quotepath=off", "ls-files", "--others", "--exclude-standard").splitlines())


# The branch's own commits since it left main, newest first, as (message, changed paths). Merges are left out, and
# only the first parent followed, so what another branch brought does not count as this one's.
def branch_commits(branch):
    log = git("-c", "core.quotepath=off", "log", "--first-parent", "--no-merges", "--name-only",
              "--format=%x01%B%x02", f"main..{branch}")
    commits = []
    for entry in log.split("\x01")[1:]:
        message, _, paths = entry.partition("\x02")
        commits.append((message, paths.split("\n")))
    return commits


# The tests-first check on these code files, at an edit (command None) or before a commit. Git is asked each time and
# nothing is saved, so switching branches, stashing or undoing a test is always seen. A deleted test does not count.
# `branch` is where the commit lands; one the line makes starts from the commits there are now.
def check_tests_first(code, uncommitted, branch, command=None):
    if not code or is_merging():
        return None
    commits = branch_commits(branch if is_commit(branch) else "HEAD")
    messages = [message for message, _ in commits]
    reason = git("config", "--get", f"branch.{branch}.noNewTests")
    changed = [path for path in uncommitted + changed_since_code_commit(commits) if (REPO_ROOT / path).is_file()]
    problem = tests_first_problem(code, changed, branch, reason, messages)
    if problem is None and command is not None:
        problem = unnamed_reason_problem(command, branch, reason, messages)
    return problem


# Every doc's text now (tracked or new, Markdown), by path from the repo's root; unreadable files left out.
def docs_now():
    docs = {}
    for path in git("ls-files", "--cached", "--others", "--exclude-standard", "*.md").splitlines():
        try:
            docs[path] = (REPO_ROOT / path).read_text(encoding="utf-8", errors="replace")
        except OSError:
            pass
    return docs


# The changed docs' last committed text, by path (none on a first commit).
def docs_at_head():
    docs = {}
    for path in git("diff", "HEAD", "--name-only", "--", "*.md").splitlines():
        text = git("show", f"HEAD:{path}")
        if text:
            docs[path] = text
    return docs


# The git part of the commands check: why the line must not run, or None.
def git_problem(line, names):
    if not names & (COMMITS | {"merge", "push"}):
        return None
    branch, merging, branches, changed = current_branch(), is_merging(), local_branches(), uncommitted_paths()
    problem = main_branch_problem(line, branch, merging, branches) or uncommitted_problem(line, changed)
    if problem is not None or "commit" not in names:
        return problem
    possible = next(on for _, name, _, on in git_commands_on_branches(line, branch, branches) if name == "commit")
    commits_on = branch if branch in possible else min(possible)
    problem = check_tests_first([path for path in changed if is_tested_code(path)], changed, commits_on, line)
    if problem is None and not merging:  # a merge's commits brought their lines already
        problem = roadmap_problem(changed, line)
    return problem


# The commands check: refuses what must not run, saves work about to be thrown away, asks before costly runs; before a
# commit, reminds of facts gone from every doc (never blocks: a number retuned on purpose vanishes too).
def check_commands(event):
    line = event.get("tool_input", {}).get("command", "")
    background = bool(event.get("tool_input", {}).get("run_in_background"))
    names = {name for _, name, _ in git_commands(line)}
    problem = (forbidden_flags(line) or sed_in_place(line) or discarding_problem(line, is_commit) or
               git_problem(line, names) or outside_the_window(line, background))
    if problem is not None:
        block(problem)
    save_before_discarding(line)
    question = costly_run(line)
    if question is not None:
        print(json.dumps({"hookSpecificOutput": {"hookEventName": "PreToolUse", "permissionDecision": "ask",
                                                 "permissionDecisionReason": question}}))
    elif "commit" in names:
        reminder = vanished_reminder(vanished_facts(docs_at_head(), docs_now()))
        if reminder is not None:
            print(json.dumps({"systemMessage": reminder,
                              "hookSpecificOutput": {"hookEventName": "PreToolUse", "additionalContext": reminder}}))


# The check of an Edit or Write: the text it would put in a build file, and tests first for the file it would change,
# when that is the repo's code.
def check_edit(event):
    tool_input = event.get("tool_input", {})
    text = tool_input.get("new_string") or tool_input.get("content") or ""
    problem = forbidden_flags_in_build_file(tool_input.get("file_path", ""), text)
    if problem is not None:
        block(problem)
    try:
        path = Path(tool_input.get("file_path", "")).resolve().relative_to(REPO_ROOT).as_posix()
    except ValueError:
        return
    if not is_tested_code(path):
        return
    problem = check_tests_first([path], uncommitted_paths(), current_branch())
    if problem is not None:
        block(problem)


# The line-endings check: rewrites a just-written file in a CRLF folder with CRLF endings.
def check_line_endings(event):
    path = Path(event.get("tool_input", {}).get("file_path", ""))
    root = Path(os.environ.get("CLAUDE_PROJECT_DIR") or REPO_ROOT)  # not the event's cwd: the shell's folder after a cd
    if not path.is_file() or not wants_crlf(path, root):
        return
    converted = with_crlf(path.read_bytes())
    if converted is not None:
        path.write_bytes(converted)


# The games check: keeps the turn going while one of Claude's game copies runs.
def check_games(event):
    pids = claudes_games(processes_named("game.exe"))
    if pids:
        block(f"Your game copies are still running (process {', '.join(map(str, pids))}). Quit each with "
              f"'game.exe --port 47620 --send quit', Stop-Process any left, check Get-Process game (CLAUDE.md rule 1).")


# The entries of a session's log, one JSON object a line; a line that can't be read is passed over, and a missing log
# has none.
def log_entries(path):
    try:
        lines = Path(path).read_text(encoding="utf-8", errors="replace").split("\n")
    except OSError:
        return []
    entries = []
    for line in lines:
        try:
            entry = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(entry, dict):
            entries.append(entry)
    return entries


# Whether a session loaded plan-change: called by Claude, or typed by the user.
def plan_change_loaded(entries):
    for entry in entries:
        content = (entry.get("message") or {}).get("content")
        if isinstance(content, str):
            if entry.get("type") == "user" and TYPED_PLAN_CHANGE in content:
                return True
            continue
        for part in content or []:
            if (isinstance(part, dict) and part.get("type") == "tool_use" and part.get("name") == "Skill" and
                    (part.get("input") or {}).get("skill") == "plan-change"):
                return True
    return False


# The decisions check: keeps the turn going once when its reply asks the user to choose and plan-change was never
# loaded, so the options are checked first. The reply comes from the event, as the log may lag behind it.
def check_decisions(event):
    if event.get("stop_hook_active") or not DECISION_HEADING.search(event.get("last_assistant_message") or ""):
        return
    if not plan_change_loaded(log_entries(event.get("transcript_path", ""))):
        block("This reply asks a \"Decision needed:\" question, but the plan-change skill wasn't loaded this session. "
              "Load it, check the question against it (each option's one pro the others lack, the table), then ask again.")


# What a session's start says of the mistakes awaiting the user's answer (`waiting`, a line each), or None.
def session_start_message(waiting):
    if not waiting:
        return None
    return ("Mistakes whose fix waits for the user's answer (docs/MISTAKES.md). Ask about each, one a message, headed "
            "\"Decision needed: mistake at <its count>\":\n" + "\n".join(f"- {line}" for line in waiting))


# The session-start check. The docs check reads the table, so its rules live in one place; imported here, as only this
# check needs it.
def check_session_start(event):
    sys.path.insert(0, str(REPO_ROOT / "tools"))
    import docs_check
    message = session_start_message(docs_check.undecided_mistakes(REPO_ROOT))
    if message is not None:
        print(json.dumps({"systemMessage": message,
                          "hookSpecificOutput": {"hookEventName": "SessionStart", "additionalContext": message}}))


# Blocks the call: Claude Code shows stderr to Claude when the exit code is 2.
def block(reason):
    print(reason, file=sys.stderr)
    sys.exit(2)


CHECKS = {"commands": check_commands, "edits": check_edit, "line-endings": check_line_endings,
          "games": check_games, "decisions": check_decisions,
          "session-start": check_session_start}

if __name__ == "__main__":
    if sys.argv[1] == "bring-back":
        bring_back(sys.argv[2:])
    else:
        # utf-8-sig: a PowerShell pipe puts a byte-order mark first.
        CHECKS[sys.argv[1]](json.loads(sys.stdin.buffer.read().decode("utf-8-sig") or "{}"))
