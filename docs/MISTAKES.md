# Mistakes

What can still go wrong in Claude's work on Mewton, since only remembering prevents it. Those something automatic now stops: `docs/MISTAKES_FIXED.md`.

The rules are the user's, made in Caracal and taken over here on Dec 18 2026:

- **What counts:** a mistake that got past its step: committed, merged or told the user, found by the user, or costing a whole redo. One Claude's own checks catch in the same step (a failing test, a planted bug missed at first, a build error) isn't written down.
- **Counting:** search both files first. One already here gets its count raised and its date updated; a new one gets a row at 1.
- **At 3, a fix is proposed:** a rule, a skill or a hook, asked as its own question headed "Decision needed: mistake at 3", with options and a recommendation, never inside a report. Before asking, search the build log and the roadmap for a fix already chosen.
- **An answer holds for its count,** written "at 3 the user approved" (or "chose", "declined"), with the fix's branch. Each case after it asks again at the new count, until a fix covers the row or the user declines one.
- **Once a hook, a test or a tool stops it,** the row moves to the fixed file and is no longer counted. One that gets through anyway moves back, its count raised.
- Counts before Dec 18 2026 weren't kept: they are the cases the build log, the commits or Claude's notes name, so they may be low.

| Mistake | Count | Last | What prevents it |
|---|---|---|---|
| The easier design recommended over the one that scales and that engines ship: a CPU table for the terrain's bounds, PCSS instead of SMRT; before them, "many times" in the user's words, counted as one | 3 | Nov 25 2026 | At 3 the user chose (Nov 25 2026) a table every recommendation carries, its first two rows deciding; now in the `plan-change` skill (`workflow-skills`) |
| An option's harm overstated, and a better option missed until the user questioned it: tests and code in one commit recommended, though it doesn't hold "tests first"; a commit that doesn't build called a problem on a branch | 1 | Dec 18 2026 | Before recommending, name the rule's purpose and check each option against it; work the claimed harm through one example |
| A finished run reported as still going: the suite had failed in a minute, behind a chained command that hung; the user waited 20 minutes | 1 | Nov 24 2026 | Run the suite alone, never chained or piped; look at its log and process before saying anything about it (root `CLAUDE.md`) |
| Code started without the explanation first, after "lets go" to an offer of one | 1 | Oct 24 2026 | `plan-change` step 6: teach first, unprompted |
| A stale test program run after a build that had failed in silence: `make` from Git Bash finds no compiler, and filtered output hid it | 1 | Nov 2026 | Build from PowerShell, check the exit code, and join tests to a build so a failed one stops them |
| A stray carriage return committed in `ROADMAP.md`: a backtick before `r` in a double-quoted PowerShell string | 1 | Nov 2026 | No backticks in double-quoted PowerShell strings: edit with Edit. The suite finds one since `lf-endings`, but not on a branch of docs alone |
| Hooks merged that judged files from the shell's folder, so after a `cd` they failed and left files LF | 1 | Nov 2026 | Before merging a hook, run it as Claude Code does, also from a subfolder (`claude-hooks-paths`) |
| The roadmap left marking phase 18 as current while phase 21 was built | 1 | Dec 18 2026 | Starting work on another phase moves its status line and `← current` in the same commit |
| A change planned and merged for a smaller gain than the roadmap's own goal for it: `vulkan_renderer.cpp` split by compile time, though phase 23's line says by system; undone the same day at the user's word | 1 | Dec 19 2026 | `plan-change` steps 2 and 3: when another roadmap line covers the same files, say so and follow its goal, or ask |
| The user told that git held every text file as LF, from a count that set 40 files apart as binary; one of them was `src/scene/culling.h`, CRLF | 1 | Dec 19 2026 | Before saying "all" from a listing, look at what it sets apart |
