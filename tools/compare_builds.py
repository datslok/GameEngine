"""Compares how make and CMake compile every file, while both build the engine (docs/architecture/build.md).

Run from the repo root, MSYS2's programs on PATH, after CMake has configured build/cmake:
  python -I tools/compare_builds.py            each file's compile command, both builds
  python -I tools/compare_builds.py --objects  also the machine code and data of each object, once both have built
Exit code 1 when anything differs.
"""

import json
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
CMAKE_FOLDER = REPO_ROOT / "build" / "cmake"

# Flags that only say where output and header lists go; those in the second set take the next word.
SKIPPED = {"-c", "-MMD", "-MD", "-MP"}
SKIPPED_WITH_VALUE = {"-o", "-MF", "-MT"}

# What only CMake adds: its name for the build, and the flag keeping file names in messages relative, as make's are.
CMAKE_ONLY = re.compile(r"-DCMAKE_INTDIR=|-fmacro-prefix-map=")


# One file's compile: its flags, put so that two commands doing the same are equal, and its object file.
@dataclass
class Compile:
    flags: dict
    object: str


# The flags as what they mean: the last -O and -std win, include folders and warnings count in order, the rest in none.
def compile_of(words, root):
    flags = {"compiler": re.split(r"[\\/]", words[0])[-1].removesuffix(".exe"), "optimisation": None, "standard": None,
             "folders": [], "warnings": [], "others": set()}
    source = output = None
    rest = iter(words[1:])
    for word in rest:
        if word in SKIPPED_WITH_VALUE:
            value = next(rest)
            output = value if word == "-o" else output
        elif word in SKIPPED or CMAKE_ONLY.match(word):
            continue
        elif word.startswith("-O"):
            flags["optimisation"] = word
        elif word.startswith("-std="):
            flags["standard"] = word
        elif word.startswith("-I"):
            flags["folders"].append(relative(word[2:], root))
        elif word.startswith("-W"):
            flags["warnings"].append(word)
        elif word.startswith("-"):
            flags["others"].add(word)
        else:
            source = relative(word, root)
    return source, Compile(flags, output)


def relative(path, root):
    return path.replace("\\", "/").removeprefix(root + "/")


# The compiles among the commands make says it would run (make -n -B), by source file.
def make_compiles(text, root):
    commands = [line.split() for line in text.splitlines()]
    return dict(compile_of(words, root) for words in commands if words and words[0] in ("g++", "gcc") and "-c" in words)


# The compiles of one configuration in CMake's compile_commands.json, by source file.
def cmake_compiles(text, configuration, root):
    compiles = {}
    for entry in json.loads(text):
        if f'-DCMAKE_INTDIR=\\"{configuration}\\"' not in entry["command"]:
            continue
        source, compiled = compile_of(entry["command"].split(), root)
        if source in compiles:
            raise ValueError(f"CMake compiles {source} twice")
        compiles[source] = compiled
    return compiles


# A line for each file compiled differently, or by one of them only.
def differences(make, cmake):
    if not make or not cmake:
        raise ValueError("no compiles to compare")
    found = []
    for source in sorted(make.keys() | cmake.keys()):
        if source not in cmake:
            found.append(f"{source}: only make compiles it")
        elif source not in make:
            found.append(f"{source}: only CMake compiles it")
        else:
            ours, theirs = make[source].flags, cmake[source].flags
            changed = [f"{kind} {ours[kind]} by make, {theirs[kind]} by CMake" for kind in ours if ours[kind] != theirs[kind]]
            if changed:
                found.append(f"{source}: " + "; ".join(changed))
    return found


# Whether two object files hold the same code and data once their debug symbols, which name folders, are taken out.
def same_object(first, second, folder, number):
    stripped = []
    for index, path in enumerate((first, second)):
        output = Path(folder) / f"{number}-{index}.o"
        subprocess.run(["strip", "--strip-debug", "-o", str(output), str(path)], check=True)
        stripped.append(output.read_bytes())
        output.unlink()
    return stripped[0] == stripped[1]


# A line for each object whose code or data differs.
def object_differences(make, cmake):
    sources = sorted(make.keys() & cmake.keys())
    with tempfile.TemporaryDirectory() as folder, ThreadPoolExecutor() as pool:
        same = pool.map(lambda item: same_object(REPO_ROOT / make[item[1]].object, CMAKE_FOLDER / cmake[item[1]].object,
                                                 folder, item[0]), enumerate(sources))
        return [f"{source}: the object differs" for source, equal in zip(sources, same) if not equal]


def main():
    differs = False
    for build, configuration, folder in [("debug", "Debug", "build"), ("release", "Release", "build/release")]:
        dry_run = subprocess.run(["make", "-n", "-B", f"BUILD={build}", "all", f"{folder}/tests.exe", f"{folder}/gputests.exe"],
                                 cwd=REPO_ROOT, capture_output=True, text=True, check=True)
        make = make_compiles(dry_run.stdout, REPO_ROOT.as_posix())
        cmake = cmake_compiles((CMAKE_FOLDER / "compile_commands.json").read_text(encoding="utf-8"), configuration,
                               REPO_ROOT.as_posix())
        found = differences(make, cmake)
        if "--objects" in sys.argv[1:]:
            found += object_differences(make, cmake)
        print(f"{build}: {len(make)} files by make, {len(cmake)} by CMake, {len(found)} differences")
        print("\n".join(found[:40]))
        differs = differs or bool(found)
    return 1 if differs else 0


if __name__ == "__main__":
    sys.exit(main())
