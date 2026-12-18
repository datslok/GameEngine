---
paths:
  - "**/*.md"
  - "docs/**"
---

# Where new information goes

Pick the narrowest home. One home per fact; elsewhere, link to it.

| Kind | Home |
|---|---|
| A step, planned or done: one short line (120 characters of prose), its branch, the doc with its plan; choices, numbers and findings go in the research doc and the build log | `ROADMAP.md` |
| How it works now | `docs/architecture/<system>.md` |
| Why, what was tried and measured (at most 10 bullets a branch) | the current phase's last part in `docs/buildlog/` (listed in `docs/BUILDLOG.md`) |
| Research and sources | `docs/research/<TOPIC>.md`, listed in `docs/INDEX.md` |
| Learning the engine (prose) | a chapter in `docs/guide/` (listed in `docs/ENGINE_GUIDE.md`), at the end of a phase |
| Features, controls (the packaged demo reads `## Controls`) | `README.md` |
| A mistake in Claude's work that got past its step, and how often | `docs/MISTAKES.md`; once something automatic stops it, `docs/MISTAKES_FIXED.md` |
| A rule for almost every task | root `CLAUDE.md` |
| A rule for one folder | `src/<folder>/CLAUDE.md` |
| A rule across folders | `.claude/rules/<name>.md` with `paths:` |
| A procedure | `.claude/skills/<name>/SKILL.md` |
| A check a tool can make | a test or a hook, not a rule |

- **Written for a reader:** docs for people follow `README.md`'s style: short paragraphs of one idea, headings, bullets with a bold lead-in, tables where data is tabular. Files Claude reads as rules stay dense, no paragraph past four sentences.
- No history or dates outside the build log, the mistakes files and `ROADMAP.md`; a user's decision keeps its date in a research doc or the build log ("the user's choice, Nov 25 2026").
- An open question gets a "Decide:" line under the roadmap step that needs it, the turn it is found.
- When behaviour changes, rewrite its section; do not append. A new rule removes or merges what it replaces.
- **Budgets** (checked by `tools/docs_check.py`, before every commit): root `CLAUDE.md` 8 KB; each folder `CLAUDE.md`, rule and skill 4 KB; `README.md` 20 KB; each architecture file 20 KB, past which it splits into narrower topics; each part of the build log and the guide 40 KB.
- **Compact, never lose meaning:** shorter wording is fine; every fact, number, reason and source survives, moved to its home when over budget (`compact-docs` skill). Delete only what is no longer true, or a duplicate (name the home kept). Before each commit the `commands` hook names what vanished from every doc; tell the user what was dropped and why.
- Before each commit, `tools/docs_reminder.ps1` names code whose architecture doc did not change; an architecture file claims folders with a `Covers:` line.
