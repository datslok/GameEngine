# The progress window

Covers: `tools/run.py`, `tools/test_run.py`, `tools/python_tests.py`

One window shows every slow command Claude runs, a progress bar a job, so the user never has to ask how far along it is.

```
python -I tools/run.py --name "Python tests" -- python -I -B tools/python_tests.py
```

The starter prints what the command prints, keeps it in `build/runs/<name>-<process>.log`, and exits with its code.

## Telling progress

A command tells its progress by lines on its output, which the starter takes out: `##progress ` and a JSON object. Flush each line.

| Object | Says |
|---|---|
| `{"steps": ["a", "b"]}` | The steps to come, by name |
| `{"start": "a"}` | A step starts; the one before it ended |
| `{"done": 3, "total": 12, "step": "vec3.cpp"}` | A count alone |
| `{"note": "2 failed"}` | A few words the row shows |

A command that tells nothing is one step, as long as last time; the first time its row shows only the time passed.

## The bar

- **Weighted by last run's times** (`Progress`, kept in `<name>.times.json`): steps differ in length, so each counts by how long it took; a new one by the mean of the others.
- **The share** p is the finished steps' expected time, plus the running step's time so far (never more than its own part), over the whole. It stays below 100% until the job ends.
- **Time left:** elapsed (1 - p) / p, right when this run is slower or faster than the last by one factor. Below 3% it is left out; past the end it says "longer than last time".

## Two programs

- The starter writes `<name>-<process>.status.json` at each message and every second; the window (`run.py --window`) reads these ten times a second. Closing the window stops no job.
- **A killed job** stops writing: after 5 s its row says STOPPED.
- **One window:** it holds a lock on `window.lock`, which Windows lets go of however it ends.
- **It must not take the keyboard:** opened with `SW_SHOWNOACTIVATE` in a console of its own. Started through `conhost.exe` by name it took the keyboard, or closed at once.
- It closes 5 s after the last job, 30 s after one that failed or was killed. Logs and statuses go after a day.

## The Python tests

`tools/python_tests.py` runs every `tools/**/test_*.py`, found, not listed, a step a test. A file that cannot be loaded fails the run.
