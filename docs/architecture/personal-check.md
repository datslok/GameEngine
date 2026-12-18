# The personal check

Covers: `tools/personal_check.py`, `tools/test_personal_check.py`, `tools/githooks/`

Git hooks that refuse a commit holding personal details, as the repo is public. Git runs them, not Claude Code, so they cover the user's commits and Claude's alike.

| Command | Does |
|---|---|
| `git config core.hooksPath tools/githooks` | Once per clone: git takes no hooks from a clone by itself |
| `python -I tools/personal_check.py staged` | The `pre-commit` hook: every line the staged diff adds; the docs check runs after it |
| `python -I tools/personal_check.py message <file>` | The `commit-msg` hook: the message, without git's `#` lines |
| `python -I tools/test_personal_check.py` | Its tests; their sample addresses are joined from pieces at run time, so the file passes its own check |

Each find prints as `personal: file:line: detail` and fails the commit. Removed lines and binary files are not checked.

- **Home folders that name someone,** Windows' or Linux', with either slash; placeholders and variables name no one.
- **Email addresses,** except GitHub's noreply ones (what commits use), the placeholder domains `example.com`, `.org` and `.net` (RFC 2606), and `git@` in a remote's address.
- **One's own list** in `~/.caracal-private.txt`, outside the repo and shared with the Caracal project: a word or phrase per line, any case, `#` for comments. Without the file only the patterns above run.
- **Not checked:** `external/`, whose licences name their authors, and the author's name on a commit, there by design.
- **Cost:** a fraction of a second a commit, growing with the lines it adds.
