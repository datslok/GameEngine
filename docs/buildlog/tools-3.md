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
- `split-renderer` (Dec 19 2026): `vulkan_renderer.cpp`, 4964 lines, cut into 13 files by job; which holds what: `src/render/vulkan/CLAUDE.md`.
  - **Where the time goes:** a file costs its headers plus its own code. Debug, each compiled alone, whole and headers only: `vulkan_renderer.cpp` 15.6 s and 3.5 s, `forest_game.cpp` 10.2 and 1.8, `application.cpp` 7.4 and 4.2, `golden_capture.cpp` 5.7 and 4.2, `debug_ui.cpp` 4.4 and 3.8. Only the first two gain from a split.
  - **Measured:** debug 16.5 s before, now 3.9 to 7.8 s a file; release 19.1 s, now 4.1 to 8.7 s. The longest is the constructor's file, which makes and frees every pass, then `drawScene`'s (6.1 and 6.8 s).
  - **The price:** 45 s more compiling in a full debug build, spread over the cores.
  - **The last 67 commits to the file:** 24 touched one part of seven, 45 also the header, which compiles all the files.
  - **Moved, not changed:** every old line stands once in the new files, and in debug each of the class's functions has the machine code it had. Release code differs where the compiler puts small functions inside their callers.
  - **No new test,** as none could fail for a move.
  - **Left out:** the header precompiled (parts 2.3 to 4.8 s, but 9.1 s to make again at each change to it); classes of their own and a shorter `drawScene`, which phase 23 has.
