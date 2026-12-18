"""Plants bugs on purpose and tells whether the tests catch each one (docs/architecture/bug-planting.md).

Run from the repo root, in the window:
    python -I tools/run.py --name "Planted bugs" -- python -I tools/plant_bugs.py <bugs file> [--build debug|release]
The bugs run side by side, and no file of the repo is changed: a C++ bug gets its own copies of the objects it changes,
linked with the others as built; a bug in a Python tool gets its own copy of tools/.
"""

import argparse
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

MSYS2 = Path("C:/msys64")
BUILD_FOLDER = Path("build/cmake")

# A bug's tests may take this long and five times what they took without one: side by side everything runs slower.
LEAST_SECONDS = 30.0
TIMES_AS_LONG = 5.0

# The most lines shown of a failure.
MOST_LINES = 3

# A run that was killed leaves its folder in the system's temp folder; one this old is removed by the next run.
WORK_PREFIX = "mewton-bugs-"
OLD_SECONDS = 24 * 3600


class PlantError(Exception):
    pass


@dataclass(frozen=True)
class Bug:
    name: str
    file: str
    tests: tuple
    # Whole lines of the file, and what takes their place.
    old: str
    new: str
    # What the tests should show differently, written before the run: a bug nothing rests on looks missed.
    expect: str

    # Tested by a tool's Python tests, so nothing is built.
    def in_python(self):
        return self.tests[0].endswith(".py")


# --- The bugs file ---

# "file:" and "tests:" lines above the first "== name" are every bug's defaults; a bug may give its own. Each bug's own
# "expect:" says what should change. "--- old" and "--- new" start its code, lines kept as written but for blank ones at
# the end.
def parse_bugs(text):
    defaults, sections = {}, []
    section, block = defaults, None
    for number, line in enumerate(text.splitlines(), start=1):
        key, colon, value = line.partition(":")
        if line.startswith("== "):
            section, block = {"name": line[3:].strip()}, None
            sections.append(section)
        elif line in ("--- old", "--- new") and sections:
            block = section[line[4:]] = []
        elif block is not None:
            block.append(line)
        elif colon and (key in ("file", "tests") or (key == "expect" and sections)):
            section[key] = value.strip()
        elif colon and key == "expect":
            raise PlantError(f"line {number}: 'expect:' goes under each bug's '== name', saying what it changes")
        elif line.strip() and not line.startswith("#"):
            raise PlantError(f"line {number} is not 'file:', 'tests:', 'expect:', '== name' or code: {line!r}")
    if not sections:
        raise PlantError("no bugs: each starts with '== name'")
    return [finished_bug({**defaults, **section}) for section in sections]


def finished_bug(section):
    missing = [key for key in ("name", "file", "tests", "expect", "old") if not section.get(key)]
    if "new" not in section:
        missing.append("new")
    if missing:
        raise PlantError(f"bug {section.get('name')!r} lacks {', '.join(missing)}")
    bug = Bug(section["name"], section["file"], tuple(section["tests"].split()), whole_lines(section["old"]),
              whole_lines(section["new"]), section["expect"])
    path = PurePosixPath(bug.file)
    swappable = path.parts[0] == "tools" if bug.in_python() else path.parts[0] == "src" and path.suffix in (".cpp", ".h")
    if not swappable or ".." in path.parts:
        raise PlantError(f"bug {bug.name!r}: only .cpp and .h files in src/ are planted for C++ tests, and files in tools/ "
                         f"for Python tests, not {bug.file}")
    return bug


def whole_lines(lines):
    text = "\n".join(lines).rstrip()
    return text + "\n" if text else ""


# The file's bytes with old's whole lines swapped for new's, its line endings kept; found anything but once, refused.
def planted(data, old, new):
    text = data.decode("utf-8")
    ending = "\r\n" if "\r\n" in text else "\n"
    lined, wanted = "\n" + text.replace("\r\n", "\n"), "\n" + old
    places = [place for place in range(len(lined)) if lined.startswith(wanted, place)]
    if len(places) != 1:
        raise PlantError(f"found {len(places)} times, not once:\n{old}")
    swapped = (lined[:places[0]] + "\n" + new + lined[places[0] + len(wanted):])[1:]
    return swapped.replace("\n", ending).encode("utf-8")


# --- Tests the branch added ---

# The C++ tests a `git diff` adds: the new lines that start a test's function.
def added_tests(diff):
    return re.findall(r"^\+void (test\w+)\(\) \{", diff, flags=re.MULTILINE)


# A test the branch added that no bug runs would make a bug only it catches look missed.
def check_added_tests_run(bugs, added):
    run = {test for bug in bugs if not bug.in_python() for test in bug.tests}
    unrun = [test for test in added if test not in run]
    if run and unrun:
        raise PlantError(f"{', '.join(unrun)}, added on this branch, is run by no bug: add it to 'tests:'")


# The routine tests (tests/test_main.cpp) added since the branch left main, in files not yet given to git too. The slow
# and parked ones can't be run by name.
def tests_added_on_branch(root):
    def git(*arguments):
        return subprocess.run(["git", *arguments], cwd=root, capture_output=True, text=True, encoding="utf-8").stdout
    diff = git("diff", "--merge-base", "main", "--", "tests")
    for path in git("ls-files", "--others", "--exclude-standard", "--", "tests/*.cpp").splitlines():
        diff += "".join(f"+{line}\n" for line in (root / path).read_text(encoding="utf-8").splitlines())
    routine = (root / "tests/test_main.cpp").read_text(encoding="utf-8").partition("routineTests{")[2].partition("};")[0]
    return [test for test in added_tests(diff) if f'"{test}"' in routine]


# --- Running programs ---

# Where the compiler and the game's DLLs are: MSYS2 is not on the PC's PATH.
def build_environment():
    folders = [str(MSYS2 / "ucrt64/bin"), str(MSYS2 / "usr/bin"), os.environ["PATH"]]
    # The starter asks Ninja and tests.exe to tell their progress; here it would only be in the way.
    kept = {name: value for name, value in os.environ.items() if name not in ("NINJA_STATUS", "PROGRESS_LINES")}
    return {**kept, "PATH": os.pathsep.join(folders)}


# Starts programs, never more at once than the PC has threads, however many bugs ask.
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
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)
                process.wait()
                code = None
            output.seek(0)
            return code, output.read().decode("utf-8", errors="replace").replace("\r\n", "\n")


def lines_with(output, pattern):
    return "\n".join([line.strip() for line in output.splitlines() if re.search(pattern, line)][:MOST_LINES])


TEST_ASSERT = r"Assertion failed: .*, file tests[/\\]"
COMPILER_ERROR = r"error:|undefined reference|undefined symbol"


# What the tests said of a bug, and the lines that say why. Only a failing test is a catch: after a crash nothing shows
# that the test checks its answer.
def verdict(code, output, python):
    if code is None:
        return "TIMED OUT", ""
    if code == 0:
        return "MISSED", ""
    failures = lines_with(output, "^FAIL: " if python else TEST_ASSERT)
    if failures:
        return "CAUGHT", failures
    return "CRASHED", lines_with(output, r"^ERROR: |^\w*Error: " if python else "Assertion failed|terminate") or f"exit code {code}"


# --- C++ ---

# tests.exe as Ninja builds it: its objects, how each is compiled and what each reads, so one can be swapped.
class CppProgram:
    def __init__(self, root, config, programs):
        self.root, self.config, self.programs = root, config, programs
        self.build = root / BUILD_FOLDER
        self.environment = build_environment()
        self.compiler = shutil.which("g++", path=self.environment["PATH"])

    def tool(self, *command):
        program = shutil.which(command[0], path=self.environment["PATH"])
        return self.programs.run([program, *command[1:]], self.build, self.environment)

    # Builds the tests as they are, then reads how. None when that worked, else the errors.
    def prepare(self):
        code, output = self.tool("cmake", "--build", ".", "--config", self.config, "--target", "tests")
        if code != 0:
            return lines_with(output, COMPILER_ERROR) or output[-2000:]
        entries = json.loads((self.build / "compile_commands.json").read_text(encoding="utf-8"))
        self.commands = {self.path(entry["output"]): entry for entry in entries}
        self.read_link()
        self.read_includes()
        return None

    # One spelling for a path, whoever wrote it: CMake, Ninja or the compiler.
    def path(self, text):
        return os.path.normcase(os.path.abspath(self.build / text))

    # The objects and libraries tests.exe is linked from, out of the file CMake writes for Ninja.
    def read_link(self):
        text = (self.build / f"CMakeFiles/impl-{self.config}.ninja").read_text(encoding="utf-8")
        link = re.search(rf"^build [^\n]*: CXX_EXECUTABLE_LINKER__tests_{self.config} ([^\n|]*).*?\n\n", text, re.M | re.S)
        self.objects = [self.path(word.replace("$:", ":")) for word in link[1].split()]
        self.libraries = re.search(r"^  LINK_LIBRARIES = (.*)$", link[0], re.M)[1]

    # Which objects read each file, from the compiler's lists, which Ninja keeps.
    def read_includes(self):
        _, output = self.tool("ninja", "-f", f"build-{self.config}.ninja", "-t", "deps")
        ours, self.readers, current = set(self.objects), {}, None
        for line in output.splitlines():
            if not line.startswith(" "):
                current = self.path(line.partition(": #deps")[0]) if ": #deps" in line else None
            elif current in ours:
                self.readers.setdefault(self.path(line.strip()), []).append(current)

    def readers_of(self, file):
        readers = self.readers.get(self.path(self.root / file))
        if not readers:
            raise PlantError(f"{file} is in no object of tests.exe")
        return readers

    # Compiles the objects that read the bug's file, in a folder whose src/ holds that file alone and comes first among
    # the include folders, so it stands in for the real one. Gives the new objects by the old ones, or the errors.
    def compile(self, bug, data, folder):
        stand_in = folder / bug.file
        stand_in.parent.mkdir(parents=True)
        stand_in.write_bytes(data)
        failed = threading.Event()

        def compile_one(numbered):
            number, built = numbered
            if failed.is_set():
                return None, ""
            entry, new = self.commands[built], folder / f"{number}.obj"
            program, _, rest = entry["command"].partition(" ")
            source = stand_in if self.path(entry["file"]) == self.path(self.root / bug.file) else Path(entry["file"])
            # No debug symbols: nobody debugs these, and compiling takes about half the time.
            command = (f'{program} "-I{(folder / "src").as_posix()}" {rest[:rest.rindex(" -o ")]} -g0 -MMD -MF "{new}.d" '
                       f'"-fmacro-prefix-map={folder.as_posix()}/=" -o "{new}" -c "{source.as_posix()}"')
            code, output = self.programs.run(command, self.build, self.environment)
            if code == 0 and f"{folder.name}/{bug.file}" not in Path(f"{new}.d").read_text(encoding="utf-8").replace("\\", "/"):
                code, output = 1, f"error: {entry['file']} reads the real {bug.file}, not through src/"
            if code != 0:
                failed.set()
                return None, output
            return (built, new), ""

        readers = self.readers_of(bug.file)
        with concurrent.futures.ThreadPoolExecutor(min(len(readers), os.cpu_count() or 1)) as pool:
            results = list(pool.map(compile_one, enumerate(readers)))
        errors = "".join(output for _, output in results)
        return dict(made for made, _ in results if made), lines_with(errors, COMPILER_ERROR) or errors[-500:]

    # Links the tests with some objects swapped. lld takes a tenth of the usual linker's time. Gives the errors, if any.
    def link(self, swapped, folder):
        words = [f'"{Path(swapped.get(built, built)).as_posix()}"' for built in self.objects]
        (folder / "link.rsp").write_text("\n".join([*words, self.libraries]), encoding="utf-8")
        linker = ["-fuse-ld=lld"] if shutil.which("ld.lld", path=self.environment["PATH"]) else []
        code, output = self.programs.run([self.compiler, *linker, "-Wl,-S", "@link.rsp", "-o", "tests.exe"], folder,
                                         self.environment)
        return "" if code == 0 else lines_with(output, COMPILER_ERROR) or output[-500:] or f"exit code {code}"

    # Run from the repo, whose assets the tests read.
    def run_tests(self, tests, folder, program, seconds=None):
        return self.programs.run([str(program), "--only", *tests], self.root, {**self.environment, **own_temp(folder)}, seconds)


# --- Python tools ---

# A temp folder of a run's own, so tests that use fixed names there don't meet.
def own_temp(folder):
    temp = folder / "temp"
    temp.mkdir(exist_ok=True)
    return {"TEMP": str(temp), "TMP": str(temp)}


# Each Python test file with the words after it: the classes or tests to run in it.
def python_tests(tests):
    runs = []
    for word in tests:
        if word.endswith(".py"):
            runs.append([word])
        else:
            runs[-1].append(word)
    return runs


# A copy of what the tools' tests read: tools/ and the files in the repo's root.
def copy_tools(root, folder):
    shutil.copytree(root / "tools", folder / "tools", ignore=shutil.ignore_patterns("__pycache__"))
    for file in root.iterdir():
        if file.is_file():
            shutil.copy(file, folder)


def run_python_tests(programs, tests, folder, seconds=None):
    environment = {**build_environment(), **own_temp(folder)}
    for words in python_tests(tests):
        code, output = programs.run([sys.executable, "-I", "-B", *words], folder, environment, seconds)
        if code != 0:
            return code, output
    return 0, ""


# --- The run ---

# One run over a bugs file: the tests without a bug first, then each bug by itself.
class Run:
    def __init__(self, root, bugs, config, least_seconds, work):
        self.root, self.least_seconds, self.work = root, least_seconds, work
        self.programs = Programs()
        self.cpp = None if all(bug.in_python() for bug in bugs) else CppProgram(root, config, self.programs)
        self.files = {file: (root / file).read_bytes() for file in {bug.file for bug in bugs}}
        self.limits = {}

    def folder(self, name):
        folder = self.work / name
        folder.mkdir()
        return folder

    # Why no bug can be judged yet, or None. Each set of tests is run and timed by itself: a name matching no test fails
    # its run, which would look like a catch. The C++ tests are linked as the bugs' are, so that is tried too.
    def problem_without_bugs(self, bugs):
        if self.cpp:
            built = self.folder("as-built")
            problem = self.cpp.prepare() or self.cpp.link({}, built)
            if problem:
                return f"The build fails without a bug:\n{problem}"
            for bug in bugs:
                if not bug.in_python():
                    self.cpp.readers_of(bug.file)

        def try_tests(numbered):
            number, (python, tests) = numbered
            folder = self.folder(f"without-{number}")
            started = time.monotonic()
            if python:
                copy_tools(self.root, folder)
                code, output = run_python_tests(self.programs, tests, folder)
            else:
                code, output = self.cpp.run_tests(tests, folder, built / "tests.exe")
            self.limits[tests] = self.least_seconds + TIMES_AS_LONG * (time.monotonic() - started)
            return None if code == 0 else f"'{' '.join(tests)}' fails without a bug:\n{output[-2000:]}"

        sets = dict.fromkeys((bug.in_python(), bug.tests) for bug in bugs)
        with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
            return next(filter(None, pool.map(try_tests, enumerate(sets))), None)

    # What became of one bug, and why.
    def judge(self, number, bug, data):
        folder = self.folder(str(number))
        try:
            if bug.in_python():
                copy_tools(self.root, folder)
                (folder / bug.file).write_bytes(data)
                return verdict(*run_python_tests(self.programs, bug.tests, folder, self.limits[bug.tests]), python=True)
            objects, errors = self.cpp.compile(bug, data, folder)
            errors = errors or self.cpp.link(objects, folder)
            if errors:
                return "BUILD FAILED", errors
            return verdict(*self.cpp.run_tests(bug.tests, folder, folder / "tests.exe", self.limits[bug.tests]), python=False)
        finally:
            shutil.rmtree(folder, ignore_errors=True)


def tell(done, total, step=""):
    print("##progress " + json.dumps({"done": done, "total": total, "step": step}), flush=True)


def remove_old_work():
    for folder in Path(tempfile.gettempdir()).glob(WORK_PREFIX + "*"):
        if time.time() - folder.stat().st_mtime > OLD_SECONDS:
            shutil.rmtree(folder, ignore_errors=True)


# Tries every bug and returns the exit code: 0 when all were caught.
def run(root, bugs, config="Debug", least_seconds=LEAST_SECONDS, added=()):
    check_added_tests_run(bugs, added)
    remove_old_work()
    with tempfile.TemporaryDirectory(prefix=WORK_PREFIX, ignore_cleanup_errors=True) as work:
        tries = Run(root, bugs, config, least_seconds, Path(work).resolve())
        changed = []
        for bug in bugs:
            try:
                changed.append(planted(tries.files[bug.file], bug.old, bug.new))
            except PlantError as error:
                raise PlantError(f"bug {bug.name!r} in {bug.file}: {error}") from None
        total = len(bugs) + 1
        tell(0, total, "without a bug")
        problem = tries.problem_without_bugs(bugs)
        if problem:
            print(problem)
            return 1
        tell(1, total)
        others = []
        with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
            judged = {pool.submit(tries.judge, number, bug, data): bug
                      for number, (bug, data) in enumerate(zip(bugs, changed))}
            for done, future in enumerate(concurrent.futures.as_completed(judged), start=2):
                bug, (word, details) = judged[future], future.result()
                if word != "CAUGHT":
                    others.append(f"{word}: {bug.name}")
                shown = "".join(f"\n    {line}" for line in details.splitlines())
                print(f"{word}: {bug.name}\n    expected: {bug.expect}{shown}", flush=True)
                tell(done, total, bug.name)
    print("\n".join([f"{len(bugs) - len(others)} of {len(bugs)} caught", *others]))
    return 1 if others else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("bugs", help="the bugs file")
    parser.add_argument("--build", choices=["debug", "release"], default="debug")
    options = parser.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    root = Path.cwd()
    try:
        bugs = parse_bugs(Path(options.bugs).read_text(encoding="utf-8"))
        return run(root, bugs, options.build.capitalize(), added=tests_added_on_branch(root))
    except PlantError as error:
        print(f"bugs: {error}")
        return 2


if __name__ == "__main__":
    sys.exit(main())
