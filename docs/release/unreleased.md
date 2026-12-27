# Changes since v10.0.0-alpha

v10.0.0-alpha is not tagged yet, and [its notes](v10.0.0-alpha.md) have what merged up to c043e3ee.

## Memory safety

- A `drop` block that holds a view of its receiver while it changes the global that is ending: `drop { val v = self.items.view() grow() println(v[0]) }` with a `grow` that adds to the list of the global. When the program ended, the view read the buffer the list had left. The block is E0377 with the checker, and without it the program stops with `value changed while a view of it is in use` (#2566).
