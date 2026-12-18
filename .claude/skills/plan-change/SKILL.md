---
name: plan-change
description: Use every time the plan changes or a new feature is planned - before a roadmap step is started, moved, added or dropped, before a rule, tool or workflow changes, before asking the user to choose, and whenever the user complains about or suggests one ("I don't like how...", "shouldn't it be..."). Thinks it through on paper; nothing is built until the user agrees.
---

# Plan a change or a feature

A complaint or an idea is a planning question, never an instruction to edit. Answer each step before the next. **Nothing but research notes (`docs/research/`) is edited until step 7.**

1. **Restate the ask** in the user's words: what they want or what bothers them, and why. If it could mean two things, ask which.
2. **Look it up, don't remember it:** grep `ROADMAP.md`, `docs/research/`, `docs/buildlog/`, `CLAUDE.md` and `.claude/rules/` for every term it touches. Note each decision found, its date and its reason.
   - **An old decision is not settled:** say "decided <date> because X; X still holds" or "no longer holds", checked against what engines ship now.
3. **Contradictions:** does it break a decision, or take away another rule's reason? Does it need something a later step builds?
4. **Everything it touches:** source, shaders and their mirrors, tests, settings and commands, docs, hooks, skills. Grep; don't list from memory.
5. **What is missing:** research not yet done (CLAUDE.md rule 2) is done now, with sources.
6. **Present it, then stop.**
   - **Teach first, unprompted,** also when the user only says "lets go" to an offer of it: the approach, the maths and physics (equations, why they hold, edge cases; university level, briefly), then more words on the software side, where they are learning: why this data structure, API or C++ feature, its cost a frame or tick, what engines do, what was left out. Define jargon at first use.
   - **The plan** as bullets, never numbers: what its cost grows with (rule 11), how the command line reaches it (rule 6), the smallest first step.
   - **A real choice** under "Decision needed:", as below. The last line asks for the go.
7. **Once the user agrees:** record the choice where its research is, with the date and nothing added; put the steps on `ROADMAP.md`; build only what they said go to, on its own branch, tests first (`add-test` skill).

**If the plan turns out wrong while building,** stop and come back to step 3 with what was found.

## A choice for the user

- One decision a message, lettered options, each with an example, pros and cons, and a recommendation.
- **Write down each option's one pro the others lack.** One with none is left out, in a line saying why; with one option left it is no choice: show the design and ask for the go.
- **Every recommendation carries this table,** and the option winning its first two rows is the pick:

| | Option A | Option B |
|---|---|---|
| Cost grows with | ... | ... |
| Current engines (sources) | ... | ... |
| Reason for the pick | ... | ... |

- A reason that says ease, "reuses code", "keeps today's look" or "an earlier note said so" means the pick is wrong: redo it.
- Change a recommendation only for a new fact or a better argument, and name it; a question from the user is not one.
