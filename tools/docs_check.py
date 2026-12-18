"""Checks that keep the docs true and small (docs/architecture/docs-check.md).

Run from the repo root: python -I tools/docs_check.py. Prints each problem and exits 1 if there are any; --report
prints warnings for the docs-review skill and never fails.
The limits are the ones .claude/rules/docs.md states; each is named once, here.
"""

import re
import sys
from pathlib import Path

KILOBYTE = 1024

# What loads into every session stays small; a reference file past its budget splits into narrower topics.
ROOT_CLAUDE_KILOBYTES = 8
RULE_FILE_KILOBYTES = 4
README_KILOBYTES = 20
ARCHITECTURE_FILE_KILOBYTES = 20

# A part of a long doc is read whole, so it stays well inside what one read takes.
PART_KILOBYTES = 40

# Long docs split into parts: each parts folder, and the index file that lists its parts.
PARTED_DOCS = {"docs/buildlog/": "docs/BUILDLOG.md", "docs/guide/": "docs/ENGINE_GUIDE.md"}

# Longer than about four sentences is a wall of prose in a file Claude reads as rules. Table rows are exempt.
LONGEST_RULE_LINE = 400

# A roadmap step is one short line; code and link targets do not count, so long branch names cost nothing.
LONGEST_ROADMAP_STEP = 120

# Twelve identical words in a row are almost never a coincidence, while shorter runs catch stock phrases.
REPEATED_RUN_WORDS = 12

# The folders docs name files from. Listed, not walked from the root: external/, build/ and the fetched assets hold
# thousands of files that are not ours.
REPO_FOLDERS = ("src", "tests", "tools", "docs", "assets/shaders", ".claude")

# Where every code file needs an architecture file's Covers: line, and what counts as code there. Not tests/: a test
# belongs to the code it tests.
COVERED_FOLDERS = ("src", "assets/shaders", "tools")
COVERED_EXTENSIONS = (".h", ".cpp", ".glsl", ".vert", ".frag", ".comp", ".mesh", ".py", ".ps1")

# The folders, and the root's build files, whose names docs may mention.
CODE_FOLDERS = ("src", "assets/shaders", "tests", "tools")
BUILD_FILES = ("makefile", "CMakeLists.txt", "CMakePresets.json")

# A bare name ending in one of these is a file, looked for anywhere in the repo.
FILE_EXTENSIONS = (".md",) + COVERED_EXTENSIONS

# Compiled files beside the sources, whose bytes hold no names.
BINARY_EXTENSIONS = (".spv", ".pyc", ".png", ".glb")

# Build outputs and fetched, git-ignored folders a doc may name: they need not exist.
UNVERSIONED_PREFIXES = ("build/", "assets/forest", "external/streamline/bin")

# Characters no repo path holds: placeholders (<name>), wildcards, commands, Windows paths, links, assignments, home
# folders (~/).
NOT_IN_PATHS = set(' <>*{}\\:$="~')

# A date as the docs write them ("2026-11-25", "Nov 25"): history, which belongs in the build log.
DATE = re.compile(r"\b(19|20)\d\d-\d\d-\d\d\b|\b(Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec)[a-z]* \d{1,2}\b")

# A timing ("16 ms", "60 fps"): measured, it belongs in the build log; a budget may stay.
MEASUREMENT = re.compile(r"\b\d+(\.\d+)? ?(ms|us|µs|fps|FPS)\b")

# Where Claude's mistakes are counted. At this count Claude asks the user for a fix, and the row's last cell records the
# answer with the count it was given at ("at 3 the user chose"); an answer holds for its count only.
MISTAKES_FILE = "docs/MISTAKES.md"
MISTAKES_FIXED_FILE = "docs/MISTAKES_FIXED.md"
MISTAKE_PROPOSAL_COUNT = 3
USERS_ANSWER = re.compile(r"\bat (\d+),? the user (?:approved|declined|chose)\b"
                          r"|\bthe user (?:approved|declined|chose) at (\d+)\b", re.IGNORECASE)

# A ticked roadmap line fixing a mistake, and its branch: "- [x] A mistake at 3: ...: `branch`".
MISTAKE_FIX_LINE = re.compile(r"^\s*- \[x\] A mistake at [^:]*:.*`([a-z0-9-]+)`\)?\s*$")


# ---- Reading docs ----


def relative(root, file):
    return file.relative_to(root).as_posix()


# A file's text, carriage returns left out (the working copy is CRLF).
def read(file):
    return file.read_bytes().decode("utf-8", errors="replace").replace("\r", "")


def files_in(root, folder):
    return [file for file in sorted((root / folder).rglob("*")) if file.is_file() and "__pycache__" not in file.parts]


def markdown_files(root):
    inside = [file for folder in REPO_FOLDERS for file in files_in(root, folder) if file.suffix == ".md"]
    return sorted(root.glob("*.md")) + inside


# The files Claude reads as instructions: CLAUDE.md files, rules and skills.
def is_rule_file(path):
    return bool(path == "CLAUDE.md" or path.endswith("/CLAUDE.md") or path.startswith((".claude/rules/",
                                                                                         ".claude/skills/")))


# Docs saying how things are now. The roadmap, build log, mistakes and research may name what is planned or gone.
def is_current_doc(path):
    return (is_rule_file(path) or path in ("README.md", "docs/INDEX.md", "docs/LAYOUT.md")
            or path.startswith(("docs/architecture/", "docs/guide/")))


def current_docs(root):
    return [(relative(root, file), file) for file in markdown_files(root) if is_current_doc(relative(root, file))]


# A doc's lines with their numbers, leaving out fenced code blocks: commands and examples there are not prose.
def prose_lines(text):
    lines = []
    in_code = False
    for number, line in enumerate(text.split("\n"), start=1):
        if line.lstrip().startswith("```"):
            in_code = not in_code
        elif not in_code:
            lines.append((number, line))
    return lines


def backticked(line):
    return re.findall(r"`([^`]+)`", line)


# A line without its `code` spans: a path or command may hold digits that are not dates or timings.
def without_code(line):
    return re.sub(r"`[^`]*`", "", line)


# ---- Sizes ----


# A file's budget in kilobytes, or None when it has none (research, the roadmap).
def budget_of(path):
    if path == "CLAUDE.md":
        return ROOT_CLAUDE_KILOBYTES
    if is_rule_file(path):
        return RULE_FILE_KILOBYTES
    if path == "README.md":
        return README_KILOBYTES
    if path.startswith("docs/architecture/"):
        return ARCHITECTURE_FILE_KILOBYTES
    if path.startswith(tuple(PARTED_DOCS)):
        return PART_KILOBYTES
    return None


def check_budgets(root):
    problems = []
    for file in markdown_files(root):
        path = relative(root, file)
        budget = budget_of(path)
        size = len(read(file).encode("utf-8"))
        if budget is not None and size > budget * KILOBYTE:
            problems.append(f"{path}: {size} bytes, over its budget of {budget} KB")
    return problems


def check_rule_lines(root):
    problems = []
    for file in markdown_files(root):
        path = relative(root, file)
        if not is_rule_file(path):
            continue
        for number, line in prose_lines(read(file)):
            if len(line) > LONGEST_RULE_LINE and not line.lstrip().startswith("|"):
                problems.append(f"{path}:{number}: a line of {len(line)} characters (at most {LONGEST_RULE_LINE}): "
                                f"split it")
    return problems


# Every bullet of ROADMAP.md is a short step: what is built and its branches, no dates. The choices, plans and
# measurements live in the research docs and the build log it links.
def check_roadmap_steps(root):
    roadmap = root / "ROADMAP.md"
    if not roadmap.exists():
        return []
    problems = []
    for number, line in prose_lines(read(roadmap)):
        step = re.match(r"\s*- (?:\[[ x]\] )?(.*)", line)
        if step is None:
            continue
        prose = re.sub(r"\]\([^)]*\)", "]", without_code(step.group(1)))
        if len(prose) > LONGEST_ROADMAP_STEP:
            problems.append(f"ROADMAP.md:{number}: a step of {len(prose)} characters of prose (at most "
                            f"{LONGEST_ROADMAP_STEP}): the detail goes in the docs it links")
        date = DATE.search(prose)
        if date is not None:
            problems.append(f'ROADMAP.md:{number}: a step with a date ("{date.group()}"): history goes in the '
                            f"build log")
    return problems


# ---- Paths ----


# Whether a code span names a file or folder of the repo, rather than a command, a placeholder or another name.
def is_repo_path(span):
    if NOT_IN_PATHS.intersection(span) or span.startswith("-") or not re.search(r"[A-Za-z]", span):
        return False
    if "/" not in span and (span.startswith(".") or not span.endswith(FILE_EXTENSIONS)):
        return False
    return not span.startswith(UNVERSIONED_PREFIXES)


def repo_file_names(root):
    names = {file.name for file in root.iterdir() if file.is_file()}
    for folder in REPO_FOLDERS:
        names.update(file.name for file in files_in(root, folder))
    return names


# A path is looked for from the repo root, src/, external/ and the doc's own folder, with or without .h or .cpp (docs
# name a module by its stem: render/gpu/cloth_gpu).
def path_exists(root, span, doc):
    bases = (root, root / "src", root / "external", doc.parent)
    return any((base / (span + suffix)).exists() for base in bases for suffix in ("", ".h", ".cpp"))


def check_paths(root):
    names = repo_file_names(root)
    problems = []
    for path, file in current_docs(root):
        for number, line in prose_lines(read(file)):
            for span in backticked(line):
                if not is_repo_path(span):
                    continue
                found = path_exists(root, span, file) if "/" in span else span in names
                if not found:
                    problems.append(f"{path}:{number}: `{span}` does not exist")
    return problems


# ---- The index ----


# The index listing a doc: docs/INDEX.md, or a long doc's own for its parts.
def index_of(path):
    for folder, index in PARTED_DOCS.items():
        if path.startswith(folder):
            return index
    return "docs/INDEX.md"


def check_index(root):
    texts = {}
    problems = []
    for file in files_in(root, "docs"):
        path = relative(root, file)
        index = index_of(path)
        if file.suffix != ".md" or path == "docs/INDEX.md":
            continue
        if index not in texts:
            texts[index] = read(root / index) if (root / index).exists() else ""
        if f"`{path}`" not in texts[index]:
            problems.append(f"{path} is missing from {index}")
    return problems


# ---- Coverage ----


# The prefixes architecture files claim on their "Covers:" line, each with the doc claiming it.
def covering_docs(root):
    docs = {}
    for file in files_in(root, "docs/architecture"):
        for line in read(file).split("\n"):
            if line.startswith("Covers:"):
                docs.update((prefix, relative(root, file)) for prefix in backticked(line))
                break
    return docs


# Every code file is claimed by an architecture file's Covers: line, so each has one place that says how it works, and
# the reminder before a commit knows which doc a change touches.
def check_coverage(root):
    prefixes = tuple(covering_docs(root))
    problems = []
    for folder in COVERED_FOLDERS:
        for file in files_in(root, folder):
            path = relative(root, file)
            if path.endswith(COVERED_EXTENSIONS) and not path.startswith(prefixes):
                problems.append(f"{path} is on no docs/architecture file's Covers: line")
    return problems


# ---- Layers ----


# docs/LAYOUT.md's table, read rather than copied, so the doc and the check cannot disagree. Rows "| layer | `folder/` |
# holds | `never/`, ... |" give each folder's layer and the lower folders it never includes; lines "- `file` includes
# `path`" under "## Known exceptions" give the includes let through.
def read_layout(root):
    layers, never, exceptions = {}, {}, set()
    layout = root / "docs" / "LAYOUT.md"
    in_exceptions = False
    for line in read(layout).split("\n") if layout.exists() else []:
        if line.startswith("## "):
            in_exceptions = line == "## Known exceptions"
            continue
        spans = backticked(line)
        if in_exceptions and line.startswith("- ") and len(spans) >= 2:
            exceptions.add((spans[0], spans[1]))
            continue
        row = re.match(r"\|\s*(\d+)\s*\|\s*`([^`/]+)/`\s*\|.*\|([^|]*)\|\s*$", line)
        if row is not None:
            layers[row.group(2)] = int(row.group(1))
            never[row.group(2)] = {name.rstrip("/") for name in backticked(row.group(3))}
    return layers, never, exceptions


# Every quoted #include in src/ comes from the file's own folder, a lower layer it may include, or a library in
# external/ (a folder not in the table).
def check_layers(root):
    layers, never, exceptions = read_layout(root)
    problems = []
    unlisted = set()
    used = set()
    for file in files_in(root, "src"):
        path = relative(root, file)
        inside = path[len("src/"):]
        folder = inside.split("/")[0]
        if file.suffix not in (".h", ".cpp") or folder in unlisted:
            continue
        if folder not in layers:
            unlisted.add(folder)
            problems.append(f"src/{folder}/ is missing from docs/LAYOUT.md's table")
            continue
        for number, line in enumerate(read(file).split("\n"), start=1):
            include = re.match(r'\s*#\s*include\s*"([^"]+)"', line)
            if include is None:
                continue
            target = include.group(1)
            target_folder = target.split("/")[0]
            if "../" in target:
                problems.append(f"{path}:{number}: includes `{target}`: write it from the src root")
            elif "/" not in target or target_folder == folder or target_folder not in layers:
                continue
            elif layers[target_folder] < layers[folder] and target_folder not in never[folder]:
                continue
            elif (inside, target) in exceptions:
                used.add((inside, target))
            else:
                problems.append(f"{path}:{number}: includes `{target}`: {folder}/ may not include {target_folder}/ "
                                f"(docs/LAYOUT.md)")
    problems += [f"docs/LAYOUT.md's exception {file} -> {target} no longer happens: remove it"
                 for file, target in sorted(exceptions - used)]
    return problems


# ---- Repeated text ----


# A doc's prose as lowercase words: letters and digits, everything else a separator.
def doc_words(text):
    words = []
    for _, line in prose_lines(text):
        words.extend(re.findall(r"[a-z0-9]+", line.lower()))
    return words


# The same fact written in two places, found by shingling (Broder 1997, how search engines spot copied pages): every
# run of twelve words is looked up in a dictionary keyed by the run, so the cost grows with the words read, not with
# pairs of docs. Reported once per pair of docs, with the first run they share.
def check_repeats(root):
    first_doc_of_run = {}
    pairs_reported = set()
    problems = []
    for path, file in current_docs(root):
        words = doc_words(read(file))
        for first in range(len(words) - REPEATED_RUN_WORDS + 1):
            run = tuple(words[first:first + REPEATED_RUN_WORDS])
            seen = first_doc_of_run.setdefault(run, path)
            if seen == path or (seen, path) in pairs_reported:
                continue
            pairs_reported.add((seen, path))
            problems.append(f'{seen} and {path} repeat "{" ".join(run)}": keep it in one, link to it from the other')
    return problems


# ---- Mistakes ----


# Each mistake fix built is named by a row of either mistakes file, so the user's answer that chose it was written in.
def check_mistake_fix_names(root):
    roadmap = root / "ROADMAP.md"
    if not roadmap.exists():
        return []
    rows = "".join(read(root / name) for name in (MISTAKES_FILE, MISTAKES_FIXED_FILE) if (root / name).exists())
    problems = []
    for number, line in enumerate(read(roadmap).split("\n"), start=1):
        fix = MISTAKE_FIX_LINE.match(line)
        if fix is not None and f"`{fix.group(1)}`" not in rows:
            problems.append(f"ROADMAP.md:{number}: the mistake fix `{fix.group(1)}` is named by no row of "
                            f"{MISTAKES_FILE} or {MISTAKES_FIXED_FILE}: write the user's answer into its row")
    return problems


# Rows of the mistakes table at the proposal mark whose fix the user has not answered, or whose count has risen since.
# The table's columns: mistake, count, last, prevention.
def undecided_mistakes(root):
    file = root / MISTAKES_FILE
    if not file.exists():
        return []
    found = []
    for number, line in enumerate(read(file).split("\n"), start=1):
        cells = [cell.strip() for cell in line.strip().strip("|").split("|")]
        if len(cells) < 4 or not cells[1].isdigit() or int(cells[1]) < MISTAKE_PROPOSAL_COUNT:
            continue
        answered = [int(at or later) for at, later in USERS_ANSWER.findall(cells[-1])]
        if not answered:
            found.append(f"{MISTAKES_FILE}:{number}, count {cells[1]}: {cells[0]}")
        elif int(cells[1]) > max(answered):
            found.append(f"{MISTAKES_FILE}:{number}, count {cells[1]}, last answered at {max(answered)}: {cells[0]}")
    return found


# ---- The docs report (warnings, never a failure) ----


# Every name in the code, its build files and its tools, in lowercase: the names a doc may put in backticks.
def code_identifiers(root):
    files = [root / name for name in BUILD_FILES if (root / name).exists()]
    for folder in CODE_FOLDERS:
        files += [file for file in files_in(root, folder) if file.suffix not in BINARY_EXTENSIONS]
    names = set()
    for file in files:
        # This check's own tests hold made-up names as data (`OldLayer`): counted, every name would seem to exist.
        if file.name == "test_docs_check.py":
            continue
        names.add(file.stem.lower())
        names.update(name.lower() for name in re.findall(r"[A-Za-z0-9_]+", read(file)))
    return names


# Whether the code has a name, in any case, whole or between underscores of a longer one: docs shorten Vulkan's names
# (`R16G16_SFLOAT` for VK_FORMAT_R16G16_SFLOAT). An extension is written as Vulkan's spec does, while its macro splits a
# number off with an underscore (requirements2, ..._REQUIREMENTS_2_EXTENSION_NAME), so those compare without any.
def code_has(identifiers, name):
    wanted = name.lower()
    if wanted in identifiers:
        return True
    if wanted.startswith("vk_"):
        joined = wanted.replace("_", "")
        return any(joined in identifier.replace("_", "") for identifier in identifiers)
    pattern = re.compile(rf"(^|_){re.escape(wanted)}(_|$)")
    return any(pattern.search(identifier) for identifier in identifiers)


# The parts of a backticked span that name code: `Type`, `function()`, `Type::member`. Only spans that look like code
# (a capital past the first letter, an underscore, :: or a call) count, so plain words (`make`, `quit`) are not names.
def code_names(span):
    looks_like_code = "(" in span or "::" in span
    parts = span.split("(")[0].split("::")
    for part in parts:
        if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*", part):
            return []
        if "_" in part or any(character.isupper() for character in part[1:]):
            looks_like_code = True
    return parts if looks_like_code else []


# What the docs-review skill reads at the end of a phase: dates and measurements that belong in the build log, and
# backticked names the code no longer has. Warnings, not failures: a budget ("16 ms a tick") is a measurement-shaped
# fact that belongs where it is.
def docs_warnings(root):
    identifiers = code_identifiers(root)
    missing = {}
    warnings = []
    for path, file in current_docs(root):
        spans_warned = set()
        for number, line in prose_lines(read(file)):
            where = f"{path}:{number}"
            prose = without_code(line)
            date = DATE.search(prose)
            if date is not None:
                warnings.append(f'{where} has a date ("{date.group()}"): history goes in the build log')
            measurement = MEASUREMENT.search(prose)
            if measurement is not None:
                warnings.append(f'{where} has a measurement ("{measurement.group()}"): if it was measured, not a '
                                f"budget, it goes in the build log")
            for span in backticked(line):
                if span in spans_warned:
                    continue
                for name in code_names(span):
                    if name not in missing:
                        missing[name] = not code_has(identifiers, name)
                    if missing[name]:
                        spans_warned.add(span)
                        warnings.append(f"{where} names `{span}`, which the code no longer has")
                        break
    return warnings


def all_problems(root):
    return (check_budgets(root) + check_rule_lines(root) + check_roadmap_steps(root) + check_paths(root)
            + check_index(root) + check_coverage(root) + check_layers(root) + check_repeats(root)
            + check_mistake_fix_names(root))


def main(arguments, root):
    if "--report" in arguments:
        warnings = docs_warnings(root) + [f"{line}: waits for the user's answer" for line in undecided_mistakes(root)]
        for warning in warnings:
            print(warning)
        print(f"{len(warnings)} docs warnings")
        return 0
    problems = all_problems(root)
    for problem in problems:
        print(f"docs: {problem}")
    return 1 if problems else 0


if __name__ == "__main__":
    # Docs hold characters the Windows code page lacks.
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:], Path.cwd()))
