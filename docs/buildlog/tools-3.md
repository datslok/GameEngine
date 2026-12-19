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
