---
name: add-test
description: Use when writing a new CPU test file in tests/ (every feature gets its tests first), to create, register and run it correctly.
---

# Add a test

Folder rules and helpers: `tests/CLAUDE.md`.

1. Create `tests/<thing>_test.cpp` with one `void test<Thing>()` running plain `assert`s. The build finds it by itself.
2. Reuse helpers from `test_levels.h`, `demo_helpers.h`, `test_jobs.h`, `forest_helpers.h`, `cloth_helpers.h`; add new shared ones there, never copy between test files.
3. Any game the test builds gets `game.useJobs(testJobs())`.
4. Register in `tests/test_main.cpp`: a forward declaration and an entry in `routineTests` (or `slowTests` if it takes many seconds and guards something rarely changed; `parkedTests` for light probes and cloth).
5. A command a feature adds is tested through `CommandRegistry::execute`.
6. Write the test before the code: a hook refuses code until a test has changed since the branch's last code commit. When to run what: root `CLAUDE.md`, rule 3.
   - Only for a change no test can see (a rename, a comment): `git config branch.<branch>.noNewTests "<why>"`, and "No new tests: <why>" in the commit message, which uses the reason up.
7. **See it fail:** once it passes, plant bugs in the code it guards (flip a comparison, drop a term, skip a step) with `tools/plant_bugs.py`, never by editing the file or a script of your own: the bugs file goes in the scratchpad, then `python -I tools/run.py --name "Planted bugs" -- python -I tools/plant_bugs.py <file>` (format, verdicts: `docs/architecture/bug-planting.md`).
   - One test alone: `python -I tools/run.py --name "Test" -- build/tests.exe --only testThing`.
   - **What it refuses** (shaders, assets, build files) is planted by an edit and undone by one, never `git checkout` on a file holding other uncommitted work.
   - Plants keep every type and compile; only `CAUGHT` counts, so a `CRASHED` bug is replaced. A test no planted bug can fail is rewritten. Say in the reply which bug it caught.
