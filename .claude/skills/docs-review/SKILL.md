---
name: docs-review
description: Use at the end of a roadmap phase, after a large feature, or when the user asks to review the docs.
---

# Docs review

Homes and budgets: `.claude/rules/docs.md`. Shrinking: `compact-docs` skill.

1. **Placement:** read every `CLAUDE.md`, `.claude/rules/*`, skill and `docs/INDEX.md`. Move each item to its narrowest home; merge duplicates into one with links to it.
2. **Truth:** check each rule and named file or function against the code; fix or delete what is stale (deletions listed for the user first). Start from `python -I tools/docs_check.py --report`: a date or measurement moves to the build log, a missing name is fixed; a setting's value (`1 ms` of baking) stays.
3. **Roadmap:** cut the finished phase to its milestone and its branch names; mark the current phase in `ROADMAP.md`, its status line and its heading (`← current`).
4. **Architecture:** each file describes the code as it is now; history and measurements belong in `docs/BUILDLOG.md`. Split any file over its budget into narrower topics.
5. **The guide (`docs/ENGINE_GUIDE.md` and its chapters in `docs/guide/`):** update the chapters the phase touched, add one for a new system (prose for a learner with a physics background); update the index's Covers line.
6. **`README.md`:** features, controls and layout current; within its budget.
7. **Memory:** project rules out of memory (they live in `CLAUDE.md`, rules or skills); duplicates merged; stale entries deleted.
8. **Mistakes:** each row of `docs/MISTAKES.md` still can happen (else it moves to the fixed file); each at 3 or past its last answer is asked about.
9. Run the suite (`powershell -File tools/visible_tests.ps1`): `python -I tools/docs_check.py` checks budgets, paths, duplicates and the index.
