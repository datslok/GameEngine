# Fixed mistakes

Mistakes in Claude's work that a hook, a test or a tool now stops; the rules for both files are in `docs/MISTAKES.md`. A count is how often one happened before its fix. One that gets through anyway moves back there.

| Mistake | Count | Last | What prevents it |
|---|---|---|---|
| Slow, GPU or golden tests run without the user asking ("don't run any slow tests, rather have me try stuff live ingame") | 3 | Oct 29 2026 | Hook (`claude-hooks`): `commands` asks the user before each |
