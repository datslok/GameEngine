# The progress window

Covers: `tools/run.py`, `tools/test_run.py`

One window shows every slow command Claude runs, a progress bar a job, so the user never has to ask how far along it is.

```
python -I tools/run.py --name "Python tests" -- python -I -B tools/python_tests.py
python -I tools/run.py --name "Build" -- make release
```

The starter prints what the command prints, keeps it in `build/runs/<name>-<process>.log`, and exits with its code.

- **Below normal priority,** which the command's processes inherit, so a call or a game keeps the CPU. `--normal-priority` for a command that measures time (the yardsticks).
- **A hook** refuses Claude's builds, tests and background commands without it (`build.md`, "Claude Code hooks").
- **The suite** (`tools/visible_tests.ps1`) is a job each for the build, the C++ tests and the Python tests (`test-lanes.md`).

## Telling progress

A command tells its progress by lines on its output, which the starter takes out: `##progress ` and a JSON object. Flush each line.

| Object | Says |
|---|---|
| `{"steps": ["a", "b"]}` | The steps to come, by name |
| `{"start": "a"}` | A step starts; the one before it ended |
| `{"start": "a", "lane": 2}` | The same, among steps side by side: it ended the one before it in its lane |
| `{"end": 2}` | A lane has no more steps |
| `{"done": 3, "total": 12, "step": "vec3.cpp"}` | A count alone |
| `{"done": 3, "total": 12, "percent": " 40%"}` | A count whose share is weighed already |
| `{"note": "2 failed"}` | A few words the row shows |

Text after the object names the step, its folders left out.

**Told to tell:** the starter sets three environment variables, which reach every program the command starts.

- `NINJA_STATUS`: Ninja puts it before each step it names, so a build gets its bar, also inside `make`. Its `%P` (Ninja 1.12) is the share of the time it predicts from its last builds; the first build counts steps.
- `PROGRESS_TIMES`: the file of last run's times, for a command that orders its steps by them.
- `PROGRESS_LINES`: `tools/cpp_tests.py`, `tools/python_tests.py` and `tests.exe` by itself then tell its tests (`tests/test_progress.h`), also `--slow`, `--parked` and `--only`. Run by hand it prints `[12/230] testVec3` instead.

A command that tells nothing is one step, as long as last time; the first time its row shows only the time passed.

## The bar

- **Weighted by last run's times** (`Progress`, kept in `<name>.times.json`): steps differ in length, so each counts by how long it took; a new one by the mean of the others.
- **The share** p is the finished steps' expected time, plus each running step's time so far (never more than its own part), over the whole. It stays below 100% until the job ends.
- **Parts:** a command in parts (CMake run again, a build, then tests) starts the bar over at each; the time left uses that part's own time.
- **Time left:** elapsed (1 - p) / p, right when this run is slower or faster than the last by one factor. Side by side it is at least what the longest running step still needs, as the others run out of work before it. Below 3% it is left out; past the end it says "longer than last time".

## Two programs

- The starter writes `<name>-<process>.status.json` at each message and every second; the window (`run.py --window`) reads these ten times a second. Closing the window stops no job.
- **A killed job** stops writing: after 5 s its row says STOPPED.
- **It opens after 3 s,** so a one-file rebuild shows none.
- **One window:** it holds a lock on `window.lock`, which Windows lets go of however it ends.
- **It must not take the keyboard:** opened with `SW_SHOWNOACTIVATE` in a console of its own. Started through `conhost.exe` by name it took the keyboard, or closed at once.
- It closes 5 s after the last job, 30 s after one that failed or was killed. Logs and statuses go after a day.
