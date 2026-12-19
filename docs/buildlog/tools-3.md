# Build log: Tools outside the phases (part 3 of 3)

## Tools outside the phases (part 3 of 3)

- `lld-linker` (Dec 19 2026): every program linked by `lld` in place of GCC's usual linker; how: `docs/architecture/build.md`.
  - **Measured** (best of 3, `ld` then `lld`): the debug game 3.1 s and 0.42 s, the debug tests 5.5 s and 0.67 s, the release game 0.95 s and 0.27 s, the release tests 1.7 s and 0.43 s.
  - **Tried first on scratch copies:** the suite passed twice with each linker in both builds, `gdb` still found functions and lines, and the game needed the same DLLs.
  - **Half the stack, found in that trial:** `lld` sets aside 1 MB where `ld` did 2 MB, so the size is now asked for. The bug-planting tool already linked with `lld`, and so had tested on the smaller one; it now takes the project's own link options.
  - **A second build time, also found there:** `lld` writes one in the debug directory, which `--anonymous` packaging left in. `strip` replaces the header's with its own, so the two differ; the first test looked for two equal ones and was wrong.
  - **What others do:** [Rust](https://blog.rust-lang.org/2025/09/01/rust-lld-on-1.90.0-stable) links with it by default on Linux since 1.90, [Chromium](https://chromium.googlesource.com/chromium/src.git/+show/main/docs/apple_platform_linkers.md) for macOS and iOS; [Unreal](https://dev.epicgames.com/documentation/unreal-engine/use-clang-to-build-microsoft-platforms-in-unreal-engine?lang=zh-CN) has it as an option on Windows that Epic does not use or test.
  - **Left out:** `lld` for debug only, as the game played would come from another linker than the one debugged; falling back to `ld` when `lld` is missing, for the same reason.
  - **Planted bugs caught: 7 of 7,** and the stack test seen to fail with `lld`'s own size.
- `split-renderer` (Dec 19 2026), undone the same day by `undo-renderer-split`: `vulkan_renderer.cpp`, 4964 lines, cut into 13 files by topic and compile time, its code only moved.
  - **Why undone:** the user: "splits should be done based on sensible refactoring, not complie time".
  - **What it gave:** 3.9 to 7.8 s a file in debug in place of 16.5 s, for 45 s more compiling in a full build.
  - **What it did not:** it stayed one class. Of about 216 data members, about 42 were used by one file alone, the constructor's aside; `drawScene`, 1306 lines, used about 128.
  - **Where the time goes,** debug, each compiled alone, whole and headers only: `vulkan_renderer.cpp` 15.6 s and 3.5 s, `forest_game.cpp` 10.2 and 1.8, `application.cpp` 7.4 and 4.2, `golden_capture.cpp` 5.7 and 4.2, `debug_ui.cpp` 4.4 and 3.8.
- `whole-suite` (Dec 19 2026): the suite runs the Python tests too, and the docs check alone when a branch changed only docs; how: `docs/architecture/test-lanes.md`. From Caracal's `tools/docs_only.py`.
  - **Why:** the hooks' own tests were run by nothing, and a branch of text alone built and tested everything.
  - **In Python, no longer in the script:** there the choice can be tested, on small git repos, with a stand-in for the starter.
  - **The debug build asked for by name** runs its C++ tests also when only docs changed.
  - **Left out:** the Python tests alone when only tools changed, as tools also drive the C++ build and tests; Caracal's `--nothing-new`, which refuses a run on an unchanged `main`.
  - **Planted bugs caught: 17 of 17,** one missed at first: the compiler's folder was already on the planting tool's own `PATH`, so the test now starts without it.
  - **Found by the suite's first run:** the planting tool took the real header for its stand-in when the repo's path ended as the bug's folder is named (`0`), which a test's temp folder does 1 time in 37. The bug was then called caught, not `BUILD FAILED`. Such a path is now a test.
- `lf-endings` (Dec 19 2026, the user's choice): every text file LF, in place of CRLF; how: `docs/architecture/build.md`, "Claude Code hooks".
  - **Why CRLF was there:** git stored LF all along, and Git for Windows turned the working copy into CRLF. The rule came with the first `CLAUDE.md` (Oct 8 2026), no reason given.
  - **Why it went:** it cost a conversion in every script that writes a file, a hook, and slips (`sed -i` three times, a stray carriage return in `ROADMAP.md`), for nothing that needs it.
  - **What others do:** [Godot](https://github.com/godotengine/godot/blob/master/.gitattributes) and [Flax](https://github.com/FlaxEngine/FlaxEngine/blob/master/.gitattributes) have LF everywhere, [Bevy](https://github.com/bevyengine/bevy/blob/main/.gitattributes) for code and shaders; [Jolt](https://github.com/jrouwe/JoltPhysics/blob/master/.gitattributes) leaves it to each PC's git.
  - **One file was CRLF in git too:** `src/scene/culling.h` ended in a carriage return alone, so git took it for a binary file and never converted it. Its whole text shows as changed in this branch's commit.
  - **Kept:** readers that accept CRLF (`settings.cfg`, the star catalogue, the command socket), as a player's file may have it.
- `close-phase-24` (Dec 19 2026): the docs review at the phase's end.
  - **Measurements out of the architecture files,** each already in this log (`velocity-in-main-pass`; phase 21's probe, twig and virtual shadow numbers), but the hooks' own time: about 80 ms a shell command, 150 ms a `git commit`, 300 ms with the docs read.
  - **A date moved here:** Passes "Twigs" is on by default by the user's choice, Nov 22 2026.
  - **A stale name:** the forest trees' `cardNormalShare` has been `foliageFacingShare` since the twigs' shaders share it.
  - **The guide** gained a chapter on building, and planted bugs and tests side by side in the one on testing.
  - **Left as they are,** the report's other warnings: settings' values, and numbers that are part of how a thing works (1980-01-01 in an anonymous package).
