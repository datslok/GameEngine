# The docs check

Covers: `tools/docs_check.py`, `tools/test_docs_check.py`, `tools/docs_reminder.ps1`

A Python script that keeps the docs true and small, so the rules in `.claude/rules/docs.md` are checked rather than remembered. It needs no build.

| Command | Does |
|---|---|
| `python -I tools/docs_check.py` | Every check; prints each problem as `docs: file:line: what`; exit code 1 on any. Git's `pre-commit` hook runs it after the personal check, on the working tree, not only what is staged |
| `python -I tools/docs_check.py --report` | Warnings for the `docs-review` skill; never fails |
| `python -I tools/test_docs_check.py` | Its tests: each builds a small repo in a temporary folder and checks one rule, for a problem and a pass |

Every limit is a named constant at the top of the script.

## The checks

| Check | Fails when |
|---|---|
| Budgets | Root `CLAUDE.md` past 8 KB; a folder's, a rule or a skill past 4 KB; `README.md` or an architecture file past 20 KB; a part of the build log or the guide past 40 KB. Carriage returns don't count |
| Rule lines | A prose line past 400 characters in a file Claude reads as rules; tables and code blocks exempt |
| Roadmap steps | A bullet of `ROADMAP.md` past 120 characters of prose, or holding a date; code spans and link targets don't count |
| Paths | A path in backticks in a current doc doesn't exist |
| Index | A doc is not listed in `docs/INDEX.md`, or a part in its own index (`docs/BUILDLOG.md`, `docs/ENGINE_GUIDE.md`) |
| Coverage | A source, shader or tool is on no architecture file's `Covers:` line. Not tests: each belongs to the code it tests |
| Layers | A quoted `#include` in `src/` comes from the same or a higher layer of `docs/LAYOUT.md`, from a folder under "Never includes", or uses `../`; a folder is not in the table; a known exception no longer happens |
| Repeats | Two current docs share twelve identical words in a row (one fact with two homes) |
| Mistake fixes | A ticked roadmap line "A mistake at N: …" ends in a branch that no row of `docs/MISTAKES.md` or `docs/MISTAKES_FIXED.md` names |

- **Current docs** say how things are now: `CLAUDE.md` files, rules, skills, `README.md`, the index, the layout, architecture files and the guide. The roadmap, build log, mistakes and research may name what is planned or gone, so paths, repeats and the report skip them.
- **A path** is a code span with a `/`, or a bare name ending as our files do. Placeholders, wildcards, commands, Windows paths, build outputs and fetched assets are none. It is looked for from the root, `src/`, `external/` and the doc's own folder, with or without `.h` or `.cpp`; a bare name anywhere in our folders.
- **Cost:** under a second a commit, growing with the docs' words and the sources' lines.

## The report

Warnings in current docs: dates and timings (history goes in the build log; a budget may stay), and code names the code no longer has. A name counts in any case, whole or between underscores of a longer one, as docs shorten Vulkan's. Also each mistake at 3 or more with cases since the user's last answer (`undecided_mistakes`).

## The reminder before a commit

`tools/docs_reminder.ps1`, a Claude Code hook, names changed sources and shaders whose covering doc did not change. It never blocks: most commits change nothing a doc describes.
