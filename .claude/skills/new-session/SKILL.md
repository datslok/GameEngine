---
name: new-session
description: Use when the user says "new session", or ends a session ("going to bed", "next time", "write it up for next time"). Makes it safe to clear the conversation.
---

# New session

Make clearing the conversation safe, without being asked for each part:

1. **Git:** commit everything on its feature branch; merge what is finished (`merge-branch` skill); push every branch, unmerged ones with `-u`. Check `git status` and that each matches GitHub (`git ls-remote origin`).
2. **Running copies:** none of Claude's games, tests, builds or measuring scripts left (`Get-Process game,tests,make,ninja -ErrorAction SilentlyContinue`); the user's own copy stays.
3. **Docs:** decisions made this session are in their research doc or the build log with their date; `ROADMAP.md` ticks what finished and lists what was planned.
4. **START HERE memory:** rewrite Claude's progress note, never append: what's done, the current branch, what's next, any question the user hasn't answered. Only what the repo can't hold; about 3 KB at most.
5. **Reply** as a short checklist: Git, running copies, docs, memory, where we stopped and what's next. The last line says they can type "/clear" now.
