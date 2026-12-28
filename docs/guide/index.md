# Guide cards

One page per topic, each readable on its own: the rules, a compiled example for each, and the three mistakes made most often with the diagnostic they give. CI compiles and runs every example.

- [language](language.md): syntax, types and statements on one page; start here
- [values-and-copies](values-and-copies.md): who owns a value; copy, move, `shared`, `nocopy`, `drop`
- [failure](failure.md): `T?`, `Result`, `try`, and what stops a program
- [collections](collections.md): lists, maps, sets, arrays of fixed size
- [strings-and-bytes](strings-and-bytes.md): text, numbers in text, binary data, JSON
- [generics-and-interfaces](generics-and-interfaces.md): interfaces, type parameters, function values
- [traps](traps.md): write this, not that; what compiles and surprises
- [borrow-checking](borrow-checking.md): what is refused, what stops at run time, how to write around it
- [concurrency](concurrency.md): tasks, channels, locks, parallel loops
<!-- unreleased -->
- [cancellation](cancellation.md): task groups; asking tasks to stop, time limits, the first answer of several
<!-- /unreleased -->
- [projects](projects.md): packages, files, commands, code of others
- [testing](testing.md): test blocks and assertions
- [ffi](ffi.md): calling C
- [performance](performance.md): what costs time, and how to measure
- [ml](ml.md): tensors and training on LibTorch
- [raylib](raylib.md): windows, drawing, input, sound
- [upgrading](upgrading.md): what changed between releases, and what to write instead
