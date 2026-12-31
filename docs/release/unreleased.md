# Changes since v10.0.0-alpha

v10.0.0-alpha is not tagged, and [its notes](v10.0.0-alpha.md) have what merged up to c043e3ee.

## Tooling

- **The documentation ships with the compiler.** Every release archive and every installer puts it in `lib/docs`, for exactly that version, and two commands print it without a network: `iron guide` (the topics; `iron guide ownership`, `iron guide std json`, `iron guide manual 6.7`, `iron guide --path`) and `iron explain E0377` (what a diagnostic means, a program that gets it, how to fix it). Every diagnostic now ends with a line `= more: iron explain <code>`: a tool that compares the whole text of a diagnostic sees one more line. `iron init` writes an `AGENTS.md` for coding agents into a new package (#3247).
