# Tests side by side

Covers: `tools/lanes.py`, `tools/test_lanes.py`, `tools/cpp_tests.py`, `tools/python_tests.py`, `tools/programs.py`, `tools/visible_tests.ps1`

The routine C++ tests and the Python tools' tests run several at once, a test a lane.

```
powershell -File tools/visible_tests.ps1 [-Build debug] [-Lanes N]
python -I tools/run.py --name "Python tests" -- python -I -B tools/python_tests.py [--lanes N]
```

`make test` runs the C++ ones too, in the order listed, as only the starter (`progress-window.md`) keeps times.

## How it works

- **The longest first,** by last run's times, read from the starter's file (`PROGRESS_TIMES`). Started last, a long test would run alone at the end. One never timed may be long, so it goes first.
- **A lane** runs one test, then takes the next. It has a temp folder of its own (`TEMP`), as some tests use fixed names there.
- **A failure stops nothing.** Every test runs; the failed ones are told at the end, each with the last 4,000 characters it printed.
- **A hung test is stopped,** with what it started: after 30 s and five times its last time, or ten minutes when it was never timed.

## Two kinds of lane

| | C++ (`cpp_tests.py`) | Python (`python_tests.py`) |
|---|---|---|
| A test runs in | A process of its own (`tests.exe --only`) | The lane's worker, kept for test after test |
| Why | A failed `assert` ends the process; starting one takes 17 ms | Loading the files takes longer than most tests |
| Tests found by | `tests.exe --list`, the routine ones | Every `tools/**/test_*.py`; a file that cannot be loaded fails the run |

- **The worker** gets names on its input and answers `passed` or `failed`. What tests print goes to a file instead, so it is never taken for an answer. A worker that ended or was stopped is replaced at the next test.
- **A lane a core** (`LANES`, half the PC's threads: 8 of 16). More gain a second at most, since two threads share each core.

**Cost** grows with the longest test, or with all the tests' time over the cores, whichever is larger. The C++ suite is at the second, so a test that builds less helps it, and one split in two does not.

## Tests share what is slow to build

A game's start takes longer than most tests' checks, so a test's parts share it.

- **`testForest`** builds two valleys: one that starts among the trees, and one for every other part. The parts that only look come first and get it `const`, so one that changes it doesn't compile. Those that change it come after, in an order that matters.
- **Every forest test** builds the small valley of `tests/forest_helpers.h`: sparse trees, two palm variants, far cards of 32 texels where the game has 128. A card's error counts in its texels, so that setting shrinks with them and a card still takes over where the game's does.
- **`testDemoGame`** gives its games one `AssetManager`, which loads each file once. Each part has its own world and game. The part that counts loaded files has its own manager too.

**One at a time still:** `--times` (`-Arguments --times`), whose numbers would be wrong side by side, and the slow and parked tests.
