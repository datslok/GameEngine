---
name: merge-branch
description: Use when a feature branch is finished and is to be merged into main, to check, merge, push and delete it the same way each time.
---

# Merge a branch

1. **Who decides:** finished work merges without asking. A change to the picture, the feel or the sound waits for the user's look first: say exactly what to look at, and merge once they approve, every step below without asking again.
2. **Finished means:** the whole suite (`powershell -File tools/visible_tests.ps1`) passed after the last change (it picks the docs check alone when only docs changed, and says why); debug and release built without warnings (read the output for `warning:`); every file committed; the `ROADMAP.md` line ticked, the build log entry in, the architecture section and `README.md` still true.
3. **Merge:** `git checkout main`, then `git merge --no-ff <branch> -m "Merge <branch>: <what it brings, one line>"`.
4. **Test on `main` only if it moved:** when `git diff --quiet <branch> main` succeeds, the merge holds the branch's files exactly. Otherwise run the suite; a failure is fixed on a new branch.
5. **Push** once the merge is seen to have worked: `git push origin main`.
6. **Delete the branch:** `git branch -d <branch>`, and `git push origin --delete <branch>` if `git ls-remote --heads origin <branch>` prints it.
7. **Check:** `git status -sb` shows `main` level with GitHub.
8. **Report** in short bold-led bullets: merged, pushed and deleted, and whether the suite ran on `main`; **what it does** in plain words; **surprises**; **tests** (counts, planted bugs caught); **not run** (golden images, GPU tests, timings); **left for later** (nothing to answer there); **next** on `ROADMAP.md`.

A question for the user is never inside the report: it opens the message, headed "Decision needed:".
