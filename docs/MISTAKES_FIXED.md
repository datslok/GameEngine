# Fixed mistakes

Mistakes in Claude's work that a hook, a test or a tool now stops; the rules for both files are in `docs/MISTAKES.md`. A count is how often one happened before its fix. One that gets through anyway moves back there.

| Mistake | Count | Last | What prevents it |
|---|---|---|---|
| Slow, GPU or golden tests run without the user asking ("don't run any slow tests, rather have me try stuff live ingame") | 3 | Oct 29 2026 | Hook (`claude-hooks`): `commands` asks the user before each |
| `sed -i` turned CRLF files into LF (`docs/buildlog/phase-06-5.md`, `phase-21-3.md`) | 2 | Nov 25 2026 | Hook (`refused-commands`): `sed -i` on a repo file is refused; change it with Edit, or a Python script that keeps endings |
| Uncommitted work lost to `git checkout -- <file>`, used to undo an experiment | 2 | Nov 2026 | Hook (`refused-commands`): the work is saved first and can be brought back; in a chain it is refused. Undo by an edit all the same |
| The hooks' own tests run by nothing, so a broken hook would have gone unseen | 1 | Dec 18 2026 | The suite (`whole-suite`): it runs every Python test after the C++ ones |
