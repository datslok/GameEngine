# Mewton

Mewton: a from-scratch C++23 engine. A genre-agnostic core for **FPS** and **MOBA** games, with genre code in modules on top; later a dressmaking game with real cloth (phases 7, 10), a real-scale solar system (13) and a flying superhero bringing down buildings by real physics (15).

Current phase and work order: `ROADMAP.md` (phase numbers are names; the file's order is the work order).

## Build and test

From PowerShell, prefix build commands with `$env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH;` (MSYS2 is not on the permanent `PATH`; the game needs `ucrt64\bin` for its DLLs). Run from the repo root: asset paths are relative.

| Command | Does |
|---|---|
| `make` / `make release` | Debug `build/game.exe` / `-O2` `build/release/game.exe`, plus shaders |
| `make run` / `make run-release` | Build and run; `GAME=<name>` picks the game (light lab by default) |
| `powershell -File tools/visible_tests.ps1` | The suite in a window the user sees: release build, C++ and Python tests; the docs check alone when only docs changed (`-Build debug`, `-Arguments --times`) |
| `make test-slow`, `test-parked`, `yardstick*`, `golden*`, `gputest` | Only when the user asks: `tests/CLAUDE.md`, `src/cloth/CLAUDE.md`, `golden` skill |

CMake, flags, dependencies, packaging: `docs/architecture/build.md`.

## Hard rules

1. **IMPORTANT: close every game copy you start, in the same step** (`--port 47620 --send quit`, then `Get-Process game`). Never end a turn with one running; never touch the user's copy. How: `drive-game` skill.
2. **IMPORTANT: research before building anything new:** how shipped games, engines and papers do it (sources, numbers), saved in `docs/` when substantial; explain the plan; build after the user's go. New work goes on `ROADMAP.md` before any code.
   - **Every new feature and change of plan goes through the `plan-change` skill.**
   - **One roadmap step at a time:** a step done is committed and told in a few lines; the next waits for the user's go.
3. **Tests first, and each seen to fail:** plant bugs in the code it guards with `tools/plant_bugs.py`, watch the test catch them (`add-test` skill). A hook refuses code until a test has changed since the last code commit. Never `-DNDEBUG`, `-ffast-math` or `-Ofast`.
   - A commit needs only its related tests (`--only`); the whole suite runs once, before merging (`merge-branch` skill).
   - While iterating, build debug and release (each shows warnings the other hides) and let the user check by eye.
4. **Layers:** a `src/` folder includes only from lower layers (`docs/LAYOUT.md`). Games never include `platform/`, `render/` or SDL (they run headless). Includes from the `src` root with the folder, never `../`.
5. **Deterministic simulation:** inside ticks no clock reads, no containers ordered by address, job results in a fixed order. A component ticks change goes into `hashSimulationState`. Never read `Input` in a tick: edges reach ticks as commands.
6. **Settings and commands:** every tunable lives in its system's settings struct, named once in its `visit()` (F5, `settings.cfg` and command line follow). Actions that are not values get a command, tested through `CommandRegistry::execute`. A feature's plan says how the command line reaches it.
7. **No duplication:** search before writing; merge near-copies into one function; each tuning value in one named place. Exception: speed (keep the fast form, say why in a comment).
8. **Shader maths** lives in `.glsl` libraries mirrored in C++ and tested (`.claude/rules/shader-mirror.md`).
9. **Branches:** one per feature, descriptive commits, nothing committed on `main`. Finished work merges without asking, but a change to the picture or the feel waits for the user's look (`merge-branch` skill).
10. Line endings are LF everywhere; a Python script writes its files with `newline="\n"` or as bytes.
11. **Build for scale and performance, not ease:** pick the design whose cost grows with what is seen or changed, not with what exists, even when it is harder to build. Each plan says what its cost grows with; say plainly where a gain is negligible, and stage hard work so each step stays testable.
    - Offering choices: recommend that design and say what current engines do; ease is a pro, never the reason for a pick.
    - Performance work comes last in a feature or stage: report a step's cost, but don't stop or reorder steps for it.
12. **IMPORTANT: two failed tries, then stop and consult the user:** say what failed and why it might, and suggest research (how others solve it) or an outside-the-box approach. Work smarter, not harder: never a third blind attempt.

## Conventions

- `Mat4` is row-major (`values[row][column]`) and multiplies column vectors (`M * v`). Right-handed; the camera looks down -Z.
- Rotations are unit `Quat`s (x y z w as glTF; `a * b` turns by b first). Euler angles only describe poses; characters and cameras keep yaw and pitch as angles.
- Style: descriptive names, a block comment above each function saying why, braces on every branch, RAII, exceptions for errors (constructors clean up and rethrow). Match the code around you.

## Where to look

- `docs/INDEX.md`: every doc, and which to read before building what.
- `docs/LAYOUT.md`: folders and layers. `docs/architecture/`: how each system works, a file a system (listed in `docs/INDEX.md`); read a system's file before changing it.
- Loaded on their own when you touch matching files: `src/<folder>/CLAUDE.md`, `tests/CLAUDE.md`, `.claude/rules/*.md`. Procedures: `.claude/skills/`.

## Docs

- **Where each fact goes, how docs are written, budgets:** `.claude/rules/docs.md` (loads with any `.md`). Over budget: `compact-docs` skill. **Never lose meaning.**
- Each feature branch: its `ROADMAP.md` line ticked, its build log entry, its architecture section rewritten, and `README.md` if players see it. End of a phase: `docs-review` skill.
- **A mistake that got past its step goes in `docs/MISTAKES.md`,** or raises its count there; at 3, propose a fix. The rules are at its top.
- **A rule, not a memory:** before saving a memory, ask whether it could be a rule instead (this file, a rule in `.claude/rules/`, a skill, or a hook if a script can check it). If so, write it there. Memory keeps only dated reminders and private facts that can't go in the public repo.

## Working with the user

- **A question for the user is headed "Decision needed:",** one a message, never tucked into a report; options and a recommendation as the `plan-change` skill says.
- **The user judges pictures and simulations by eye:** no game runs, captures, GPU timings or slow tests unasked. Build, run the CPU tests, then say exactly what to look at: game, view, keys, settings.
- **"Set X so I can see it" goes in `settings.cfg`,** never in the code's defaults, with no test run; set it for them and say its state.
- Builds, tests and background commands run through `python -I tools/run.py --name "..." -- <command>` (a hook refuses them without it), so the user sees their progress in a window, at low priority; `--normal-priority` for timings (`docs/architecture/progress-window.md`).
- Long runs (suite, builds, measurements) go in the background while other work goes on. Before saying one is still going, look at its log and process.
- Commands for the user to type need no `PATH` prefix. A session's end, or "new session": `new-session` skill.
