# tests/

- Plain `assert` tests, one `testXxx()` a file. Adding one: `add-test` skill.
- A part that needs a built game takes the test's shared one (`const` when it only looks) or its shared `AssetManager`, never a new one unasked: `docs/architecture/test-lanes.md`.
- No GPU or window. GPU tests (`tests/gpu/`, `make gputest`) are their own program, never registered in `test_main.cpp`.
- Never compile with `-DNDEBUG` (every assert would vanish).
- The tools' tests are Python, beside each tool (`tools/test_docs_check.py`): `python -I -B <file>`, all of them by `tools/python_tests.py`, which the suite runs after the C++ ones. The docs are checked by `tools/docs_check.py`, not here.

## Lists in `test_main.cpp`

| List | Holds | Run |
|---|---|---|
| `routineTests` | Everything else | `tools/visible_tests.ps1` (release; `-Build debug`), side by side (`docs/architecture/test-lanes.md`); `--times` runs them one by one and lists the 30 slowest; `tests.exe --only <name>...` runs just those (seeing a planted bug fire) |
| `slowTests` | Many seconds, guarding things rarely changed: cloth solvers, the golden views' scenes | `make test-slow`, only when asked or before a golden run |
| `parkedTests` | Work on hold: light probes, cloth, signed distance field | Never; fixed when that work resumes |

## Shared helpers (add to these, don't copy)

| File | Holds |
|---|---|
| `test_levels.h` | `near`, `throwsInvalid`, `block`, `flatLevel`, `addRamp` |
| `demo_helpers.h` | `tickSeconds`, `mobaInput`, `firstPersonInput`, `runTicks`, `runFrame` |
| `test_jobs.h` | `testJobs`: give it to every game a test builds (`Game::useJobs`) |
| `forest_helpers.h` | `TestForest`, `FieldCounter`, `trianglesFaceTheirNormals` |
| `cloth_helpers.h` | `untetheredSettings` |
| `cull_helpers.h` | `randomCullScene`, `packCullSceneLevels` (GPU-driven drawing's scenes); `testView`, `cutView`, `placedInstance`, `stillRecord` (mesh cluster views) |
| `planting_helpers.h` | `straightMaps`, `rollingGround`, `threeLayers`, `samePlant` (planting from maps) |
| `twig_helpers.h` | `scatteredTwigs` (twigs through a crown, for twig sets and their far levels); `standInFarLeaves`, `standInFarShapes` (far levels' inputs) |
| `mesh_helpers.h` | `rippledSheet` (a curved open sheet for mesh tools); cluster cuts: `positionNumbers`, `openEdges`, `enclosedVolume` |

## Known issue

The glTF tests use a fixed temp folder and throw if it exists; a failed assert leaves it behind when run by `--only` (the suite gives each lane its own). Delete `game_engine_gltf_*` in the system temp folder.
