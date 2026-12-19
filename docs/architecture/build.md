# Build

Covers: `makefile`, `CMakeLists.txt`, `CMakePresets.json`, `tools/package_demo.py`, `tools/test_package_demo.py`, `tools/hooks/`, `tools/fetch_streamline.py`

CMake says how the engine is built (`CMakeLists.txt`), Ninja builds it, and the makefile gives both short names.

## CMake and Ninja

| Command | Does |
|---|---|
| `make`, `make release`, `make run GAME=forest`, ... | What people and scripts use: configures when needed, builds, runs (`README.md`) |
| `make tests` | The test program, not run |
| `cmake --preset mewton` | Configures `build/cmake/`; a build does it again by itself when `CMakeLists.txt` changes, make when the presets do |
| `cmake --build --preset debug` (or `release`) `--target game` | What make runs; also `tests`, `gputests`, `shaders` |

- **Sources are found, not listed:** `src/**/*.cpp`, `tests/*.cpp` and `tests/gpu/*.cpp`, looked for at every build (`CONFIGURE_DEPENDS`), so a new file needs no change.
- **One object per source,** in `build/cmake/CMakeFiles/`; the game and both test programs link the same engine objects (an `OBJECT` library).
- **What rebuilds:** a file whose own command, source or headers changed. Ninja keeps each command, so a flag changed for one file rebuilds that file, not everything. One changed file takes about 3 s.
- **Parallel on every core** (`make JOBS=1` to override).
- **One build folder for both builds** (the "Ninja Multi-Config" generator), so they share one record of the shaders. With a folder each, every shader would compile again at each switch between them, as each sees the other's newer file.
- **Flags** are set for C and C++ each, since CMake's own hold `-DNDEBUG` for a release. A file with flags of its own (`add_flags`) that does not exist stops the configuring, so a renamed file can't lose them.
- **Linked by `lld`** (`CMAKE_LINKER_TYPE`), 3 to 8 times as fast as GCC's usual linker. Linking costs by the size of the whole program, at every change.
  - Without it, configuring stops and names the package: another linker would make another program of the same sources.
  - **2 MB of stack for every thread** (`--stack`), the usual linker's size: `lld`'s own is 1 MB. `tests/program_stack_test.cpp` reads what a running program got.
- **File names in asserts** stay relative to the repo (`-fmacro-prefix-map`), as CMake gives the compiler full paths.
- **External C:** MikkTSpace, volk and bc7enc's encoder with `gcc -std=c99`; Dear ImGui and the other vendored C++ with `-Warray-bounds` off for their files only.
- **Editors** find every file's command in `build/cmake/compile_commands.json`.

## Two builds

| | `make` (debug) | `make release` |
|---|---|---|
| Folder | `build/` | `build/release/` |
| Flags | `-std=c++23 -Wall -Wextra -g -O0` | same with `-O2` |
| Exceptions | `src/cloth/`, the signed distance field and the sky visibility bake (with the level's ray code) at `-O2`: too hot to run unoptimised | — |

- `make BUILD=debug|release` picks the build; the `-release` names re-run make with `BUILD=release`. Each build has its own objects, so switching never rebuilds the other.
- Both keep `-g`. Never `-DNDEBUG` (tests rely on `assert`), never `-ffast-math` or `-Ofast`, which turns it on. Planting's files (`scene/planting`, `planting_maps`, `terrain_heights`) add `-ffp-contract=off`: they must round as the GPU's `precise` copy does (`planting.md`).
- Tiny maths (`Vec2`, `Vec3`, `Vec4`, `Mat4 * Vec4`, `transformPoint`, `transformDirection`) is defined in headers so it inlines. `-flto` is not used: a one-file rebuild took 20 s instead of 3 for 3-9% speed.

## Shaders

- `glslc --target-env=vulkan1.3 -Isrc`: `.vert`, `.frag`, `.comp`, `.mesh` in `assets/shaders/` → `.spv`.
- glslc's `-MD` files in `build/cmake/shaders/` rebuild a shader when an included file changes.
- Shaders include the macro-only `*_shared.h` headers they share with C++ (rule: `.claude/rules/shader-mirror.md`).

## Dependencies

| Library | Where | Note |
|---|---|---|
| lld, SDL3, SDL3_image, glslc (`shaderc`), Vulkan headers, validation layers | MSYS2 | Install: `README.md` |
| cgltf, MikkTSpace, meshoptimizer v1.3 (with `external/meshoptimizer/clusterlod.h`), Dear ImGui 1.92.9b (SDL3 and Vulkan backends) | `external/`, unmodified | |
| bc7enc (BC7 encoder, C; decoder, C++; MIT or public domain) | `external/bc7enc`, unmodified | Commit in `VERSION.txt`; `-O2` in debug too |
| volk, vk-bootstrap, VMA | `external/`, unmodified | Versions in each `VERSION.txt`, matched to MSYS2's Vulkan headers |
| FidelityFX FSR 3.1 (SDK v1.1.4, last with Vulkan) | `external/fidelityfx`, DLL committed | Loaded at run time (`SDL_LoadObject`); without it FSR is unavailable |
| NVIDIA Streamline (DLSS) | MIT headers in `external/streamline/include`; DLLs fetched by `python tools/fetch_streamline.py` | Signature-checked at load (`-lwintrust -lcrypt32`); started before the device |

- Every Vulkan call goes through volk (`-DVK_NO_PROTOTYPES`); nothing links against the loader.
- The build copies the FSR and Streamline DLLs beside each build's exe.
- The validation layers live in `C:\msys64\ucrt64\bin`, where the loader does not look: the makefile exports `VK_ADD_LAYER_PATH`; set it yourself to start `game.exe` another way.
- The validation callback skips one warning, `rw_luma_history` (a bug in AMD's DLL).

## Packaging

`python tools/package_demo.py` → `build/MewtonDemo.zip` for a PC without MSYS2:

- The stripped release exe, DLLs found by following import tables with MSYS2 `objdump`, plus SDL3_image's decoder DLLs for the formats the assets use (loaded at run time, so invisible in import tables). Fails if an imported DLL is neither packaged nor part of Windows.
- `assets/` without shader sources, and a README whose controls come from `README.md`'s `## Controls` (`readme_controls`).
- `--anonymous`: `build/Demo.zip`, controls cut to their first phrase (`brief_action`), entries dated 1980-01-01, both build times in the exe zeroed (`clear_build_time`): the PE header's, which `strip` writes, and the debug directory's, `lld`'s.
- Tests: `tools/test_package_demo.py`, of the build times only, on a real small program.
- Needs a real Python (`winget install Python.Python.3.13`); the `WindowsApps` one is a Store placeholder.

## Claude Code hooks

`tools/hooks/claude_hooks.py` holds the checks Claude Code runs around Claude's tool calls, registered in `.claude/settings.json`. Each enforces a hard rule from `CLAUDE.md` that a script can check, so the rule holds even when Claude forgets it.

| Check | When | Does |
|---|---|---|
| `commands` | Before every Bash or PowerShell command | Blocks a build with `-DNDEBUG`, `-ffast-math` or `-Ofast` (below); blocks `sed -i` on the repo's files, any commit on `main` outside a merge, merges into `main` without `--no-ff`, and a merge or push while files are uncommitted; blocks builds, tests and background commands outside the progress window (below); saves uncommitted work before a command throws it away (below); blocks a code commit without `ROADMAP.md` (below); asks the user before golden, GPU, slow, parked and yardstick runs; before a commit, reminds Claude of facts gone from every doc (below) |
| `edits` | Before an Edit or Write | Blocks code while no test has changed since the branch's last code commit (below; `commands` checks again before a commit), and the forbidden flags in a build file (below) |
| `line-endings` | After an Edit or Write | Turns CRLF into LF in the project's text files (below) |
| `games` | When Claude ends a turn | Keeps the turn going while a game copy with `--port 47620` (Claude's, never the user's) runs |
| `decisions` | When Claude ends a turn | Keeps the turn going once when the reply asks a "Decision needed:" question and the `plan-change` skill was never loaded this session (below) |
| `session-start` | When a session starts, is resumed, cleared or compacted | Tells Claude and the user of each mistake in `docs/MISTAKES.md` whose fix waits for the user's answer (`undecided_mistakes` in `tools/docs_check.py`) |

- **Paths from the project's root:** the hooks name their scripts by `$CLAUDE_PROJECT_DIR`, and `line-endings` tells the project's files by it, since a `cd` leaves the shell (and the hook's `cwd`) in a subfolder.
- **Blocking:** exit code 2, the reason on stderr for Claude; a question is the PreToolUse `ask` permission decision.
- **Facts gone from every doc** (`doc_facts`, `vanished_facts`): a changed doc's backticked names, link targets and numbers (a decimal, two digits or a unit, kept with it) at `HEAD`, against every Markdown file now, tracked or new. A fact moved to another doc passes, but history (`docs/buildlog/`, `ROADMAP.md`) keeps only history's facts, so the build log naming a fact does not stand in for its description dropped elsewhere; one gone is named (up to 30), as a reminder, never a block: a number retuned on purpose vanishes too. Reworded meaning without a name or number is not seen: the rule in `CLAUDE.md` covers it.
- **What a line runs** (`commands_run`): split at `&&`, `||`, `;`, `|`, `&`, brackets and line breaks, with quoted text, heredoc bodies and comments set aside, so a message naming a command runs none.
  - The hook runs before the line, so a branch made or left in it (`git checkout -b x && git commit`) is followed: surely through `&&`; after any other break the switch may have failed, so both branches are possible.
  - Commands on another repo (`git -C`, or after `cd <folder> &&`) pass.
  - **Not seen:** what a script file, `bash -c "..."` (but for forbidden flags) or a quoted `$(...)` runs.
- **Forbidden flags** (`forbidden_flags`): refused when given to a program that builds (`BUILDERS`: CMake, Ninja, make and the compilers) or put in a flags variable (`CXXFLAGS=`, `export`, `$env:`), also inside `bash -c` or `powershell -Command`. Naming one in a message, a search or a file's text passes.
  - **In a build file** (`forbidden_flags_in_build_file`): refused outside comments in the makefile, `CMakeLists.txt`, `.cmake` files and `CMakePresets.json` or `CMakeUserPresets.json`, also CMake's bare `NDEBUG`, which defines the macro without `-D`.
  - **Not seen:** a build in a script file, even one the same line writes; the flags CMake adds itself when a build file sets none.
- **The progress window** (`outside_the_window`): a builder, `tests.exe`, `gputests.exe`, `tools/cpp_tests.py`, the Python tests' files and `tools/plant_bugs.py` run through `tools/run.py`, whose window shows them and which lowers their priority. The refusal gives the command to run instead.
  - **In the background** (the tool's `run_in_background`) every line needs the starter, the suite's script or `game.exe` in it.
  - **`make run`** is refused also through the starter: the game would get the build's low priority.
  - **Let through:** asking a build tool something (`make -n`, `ninja -t`, `g++ --version`), `cmake` without `--build`, and other repos.
  - **Not seen:** a build inside a script file; a background line's other commands, once one is in the window; a lone `&`.
- **Work thrown away** (`save_before_discarding`): `git checkout` of files, `restore`, `reset --hard` or `--merge`, `clean`, `stash` and a forced switch, run alone, first have every uncommitted and new file saved as a commit on no branch, `refs/discarded/<time>`.
  - **Back:** `python -I tools/hooks/claude_hooks.py bring-back refs/discarded/<time> [file ...]`, byte for byte (no line-ending conversion); what the files hold then is saved first. The saves: `git for-each-ref refs/discarded/`.
  - **Refused:** in a chain, since the save comes before the line starts and would miss what the line wrote; `clean -x`, since ignored files are in no save; and when the save fails.
  - Saves stay 14 days, are never pushed by a normal push, and cost time by the files changed. A staged version that differs from its file is not saved. `stash drop` and `clear` save the stashes.
- **Tests first** (`check_tests_first`): code is `.cpp` and `.h` in `src/`, the shaders, and Python in `tools/`; a test is `.cpp` or `.h` in `tests/`, or a tool's `test_*.py`.
  - **Worked out from git each time,** nothing saved: the uncommitted and new files, plus the branch's own commits back to its last one holding code. Merged commits and deleted tests do not count; resolving a merge is let through.
  - **An exception** is git's setting `branch.<branch>.noNewTests`, which goes with the branch when it is deleted. The commit message must hold "No new tests: " and the reason, which uses it up. `main` takes none.
  - **Not seen:** whether the test is any good, or was seen to fail (`add-test` skill); code a script writes is seen only at the commit.
- **The roadmap line** (`roadmap_problem`): a commit that changes code, as tests first counts it, changes `ROADMAP.md` too: each step's commit ticks or rewrites its line. An earlier commit's change does not count; finishing a merge is let through.
  - **An exception** is "No roadmap line: " and the reason in the commit message, for a small fix no line describes.
  - **Not seen:** whether the roadmap's change is the right one; a message given by `-F <file>`, so its reason goes in the command.
- **Questions for the user** (`check_decisions`): the heading counts where it opens a line, after Markdown's marks at most. The reply comes with the event; whether the skill was loaded, by Claude or typed by the user, is read from the session's log.
  - **Held once:** the second try passes even without the skill (`stop_hook_active`), so a turn can't loop.
  - **Not seen:** a question without the heading, and whether the skill, once loaded, was followed.
  - **Cost:** the log is read only when the heading is there.
- **Cost:** Python started at every shell command, git asked at a commit, every doc read when docs changed; the games check lists processes with `tasklist` and asks PowerShell for command lines only when a `game.exe` runs.
- **Line endings** are LF in git and in the working copy: `.gitattributes` says so, over each PC's own git setting (Git for Windows writes CRLF by default), and `.vscode/settings.json` for new files.
  - **The hook** is for Claude's Edit and Write. What a script writes is seen by a test (`test_the_repo_is_lf`), which finds a carriage return in any tracked text file.
  - **A clone from before the switch** keeps its CRLF files until they are checked out again: with nothing uncommitted, `git rm -r --cached -q .`, then `git reset --hard`.
- **Tests:** `python -I tools/hooks/test_claude_hooks.py`, each check's cases plus whole runs fed hook JSON.
- The commit attribution check lives in the user's own Claude settings folder, outside the repo, since it covers every project.
