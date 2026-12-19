# Planting bugs

Covers: `tools/plant_bugs.py`, `tools/test_plant_bugs.py`

A test proves something once it has been seen to fail. This tool puts bugs into the code on purpose and tells whether the tests catch each one. (The forest's plants are another matter: `planting.md`.)

```
python -I tools/run.py --name "Planted bugs" -- python -I tools/plant_bugs.py <bugs file> [--build debug|release]
```

It exits with 0 when every bug was caught, 1 when one was not or the tests fail without a bug, and 2 when the bugs file is refused.

## The bugs file

Written in the scratchpad, never in the repo:

```
file: src/core/float_tolerance.cpp
tests: testFloatTolerance

== the difference halved
expect: twice the tolerance is accepted
--- old
    return difference / allowed;
--- new
    return 0.5f * difference / allowed;
```

- **`file:` and `tests:`** above the first `==` count for every bug; a bug may give its own.
- **`tests:`** holds routine tests of `tests.exe`, or Python test files, each followed by the classes to run in it (`tools/hooks/test_claude_hooks.py OutsideTheWindow`).
- **`expect:`** says what the tests should show differently, for each bug. A bug nothing rests on looks missed, so it is thought through before the run.
- **The old code** is whole lines, found exactly once. Every bug is checked before anything is built.

## Verdicts

| Verdict | Means |
|---|---|
| `CAUGHT` | An assert in `tests/` fired, or a Python test failed (`FAIL`) |
| `MISSED` | The tests passed: the test is weak, or the bug changes nothing |
| `CRASHED` | The program ended some other way: an assert inside the engine, an exception, a bad pointer. No catch, since the test's own check was never shown to work |
| `BUILD FAILED` | It does not compile or link |
| `TIMED OUT` | Over 30 s and five times what the tests took without a bug; stopped, with what it started |

## Before any bug

- **The tests must pass without one,** each set by itself: a name matching no test fails its run, which would look like a catch.
- **Every routine C++ test the branch added must be run by some bug,** else the run is refused and the test named: a bug only that test catches would look missed. They are read from git, with files not yet given to it.

## How a C++ bug gets in

No file of the repo is changed, so a killed run leaves no bug behind.

- `tests.exe` is built first, as it is. Its objects, libraries and link options are read from the file CMake writes for Ninja, the compile commands from `compile_commands.json`, and what reads each file from `ninja -t deps`.
- Only the objects that read the planted file are compiled again, into the bug's own folder. A `src/` there holding that file alone comes first among the include folders, so it stands in for the real one.
- They are linked with the other objects as built, by the project's own linker and options (`build.md`), without debug symbols.
- A header included without its folder would be found beside its reader, past the stand-in. The compiler's own list of files read shows it, and the bug is `BUILD FAILED`, never `MISSED`.

## Side by side

- Bugs run at once (`tools/programs.py`), with never more programs started than the PC has threads.
- Each has its own temp folder (`TEMP`), as some tests use fixed names there.
- A bug in a Python tool gets a copy of `tools/` and of the files in the repo's root, and its tests run there.
- The folders are in the system's temp folder and go after each bug. What a killed run left goes with the next run a day later.

**Cost** grows with the files a bug reaches: one object for a `.cpp` (two such bugs: 5 s in debug, 3 s in release, start to finish), 25 at the median for a header, 453 for `vec3.h` (over a minute each).

**Not covered:** shaders, assets and build files are refused. Slow, parked and GPU tests can't be run by name.
