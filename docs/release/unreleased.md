# Changes since v10.0.0-alpha

v10.0.0-alpha is not tagged yet, and [its notes](v10.0.0-alpha.md) have what merged up to 6643a624.

## Memory safety

- A `drop` block that holds a view of its receiver while it changes the global that is ending: `drop { val v = self.items.view() grow() println(v[0]) }` with a `grow` that adds to the list of the global. When the program ended, the view read the buffer the list had left. The block is E0377 with the checker, and without it the program stops with `value changed while a view of it is in use` (#2566).

## Tooling

- **The documentation ships with the compiler.** Every release archive and every installer puts it in `lib/docs`, for exactly that version, and two commands print it without a network: `iron guide` (the topics; `iron guide ownership`, `iron guide std json`, `iron guide manual 6.7`, `iron guide --path`) and `iron explain E0377` (what a diagnostic means, a program that gets it, how to fix it). Every diagnostic now ends with a line `= more: iron explain <code>`: a tool that compares the whole text of a diagnostic sees one more line. `iron init` writes an `AGENTS.md` for coding agents into a new package (#3247).
