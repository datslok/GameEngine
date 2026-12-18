---
name: compact-docs
description: Use when a doc, CLAUDE.md, rule or skill is over its budget, has grown hard to read, or the user asks to shorten docs. Shrinks them without losing a fact.
---

# Compact docs without losing meaning

Budgets and homes: `.claude/rules/docs.md`. **Meaning comes before size:** if a cut would blur a reason, a condition, a number, an example, or who decided and when, split the file instead.

## Order of cuts, cheapest loss first

1. **Move, don't delete:** history and measurements to the build log, research to its research doc, a procedure to a skill.
2. **Duplicates become links** to the one home.
3. **Split by topic** into narrower files, each listed in `docs/INDEX.md`; never mid-topic just to fit.
4. **Rules a tool can check become the tool;** then delete the prose.
5. **Then wording:** prose into bullets and tables, filler cut. Keep every name, number with its unit, link, example and reason.
6. **Delete only** what is no longer true (check first) or a duplicate whose home is named.

## Root CLAUDE.md cannot split

It loads into every session in full. Before adding, ask whether it is a rule for almost every task; merge it with the rule it overlaps; leave one line and a link there, the detail in a path rule or a skill.

## Check and report

- Every name, link and number of the old text is still somewhere: moved (say where), stale (say why) or restored.
- Tell the user what was dropped and why. Never compact and change meaning in the same commit.
