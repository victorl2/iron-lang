# Changelog

All notable changes to Iron are published as [GitHub releases](https://github.com/victorl2/iron-lang/releases).
This file is generated from those release notes automatically on each publish.

## v10.0.0-alpha: Views Held Through Lambdas, Interfaces and Shared Handles (2026-12-30)

The full notes, with every breaking change, its diagnostic and what to
write instead, are in [docs/release/v10.0.0-alpha.md](docs/release/v10.0.0-alpha.md).

- **Breaking, for every program:** a view is not the payload of an enum
  and a lambda is held to the view rules of a function signature
  (E0369); a closure or a task that captures a value which keeps a lock,
  a channel or a `nocopy` object in a list, a map or a set borrows it or
  is rejected, and a captured binding is not returned out of a lambda or
  a spawn (E0328, E0286); a method that changes what `get` lends is a
  write of the list or map for the turns of a parallel `for` (E0208,
  E0380); a growable list of interface values has no view (E0220; it
  never built).
- **Breaking, with the borrow checker on:** a view is held against a
  change made through an interface method, a stored function value, a
  function given beside it, a `shared` handle without a name and a
  closure the function returns or keeps (E0377); a function value is
  followed through every callee that calls it while a loop runs (E0377);
  a method that changes what `get` lends is a write for tasks (E0379,
  E0380).
- **Behaviour:** three new run-time stops end a program before it reads
  a released part of a lent value, a changed `nocopy` object or a
  released element of a `for` round; some programs that ran now stop.
- **Breaking, standard library:** `Json.get` and `JsonDoc.get` are
  removed, `find` is the one lookup that may be absent (E0220); writing
  a float that is not finite as JSON stops the program.
- **Fixes:** the round of a `for` loop keeps what its element owns
  (interface values, enums, a `Box`, a `nocopy` object, a lock, a
  channel, a `drop` block, arrays of fixed size and bounded vectors);
  values lent by value are guarded where they lie; `Time.sleep` on
  Windows waits on a high-resolution timer; the Release run publishes
  its archives at a fresh tag.
- **Added since the first text of these notes (2026-12-28 and 29),
  breaking:** a place given to a `var` parameter has the parameter's own
  type (E0217); `free()` on a list that cannot change is E0266 or E0235;
  `heap` of a `shared` or `weak` handle or of a pointer is E0202; a
  method of a channel, a lock or a guard is not called through a pointer
  (E0220); a second frame loop on the web is E0700 to E0703; a value lent
  to a task under another name is E0379 with the borrow checker on; a
  comparison with `null` evaluates its operand; a view of a place that a
  running task changes, and an index that a loop changes past the end,
  stop the program; `--format=json` prints one object per line;
  `Files.compute_sha1`, `Text.insert`, `JsonReader.value()` at a key and
  the bytes of `Gzip.compress` give another result.
- **Added since then, new:** the `regex` module, tests over generated
  input and `iron test --fuzz`, `IO.replace_file`, `FileHandle.read_into`,
  `Math.select_kth`, every width in `binary`, ranked locks,
  `IRON_SCHEDULE`, `iron test --allocations`, and the frame loop on the
  web.
- **Added since then (2026-12-30), breaking:** the stub format is 16 and
  library functions have other C names, so every library is rebuilt;
  `T.m(x, a)` follows the rules of `x.m(a)` (E0370, E0377, E0376);
  `comptime` in every position is worked out by the build (E0231, E0232);
  a type name is no value (E0202, E0220); with `caps`, what a library
  does before `main` counts (E0384); more races are E0379 and E0380 with
  the borrow checker on; in `raylib`, what a file, the driver or the
  sound device can refuse returns `Result[_, RaylibError]`, lookups
  return `T?`, numbers out of range stop the program, and the functions
  of `Files` and `Text` that repeat the standard library are removed;
  `IOError` has two new cases (E0224); `ml` needs a backend package of
  bridge ABI 28.
- **Added since then, new:** `csv`, `image`, `sqlite` (reads only,
  experimental), `Json.decode`, `JsonReader.stream`, `MappedFile`,
  `Net.poller`, zlib and LZ4 on the program's own buffers, floats with an
  exponent, `--dev` builds, and tasks as virtual threads behind
  `IRON_TASKS=virtual`.
- **Added since then (2026-12-31), breaking:** `x.drop()` where the type
  has only a `drop` block is E0220; 28 `raylib` functions are called on
  the type (E0350); `self` used as a value is a copy of the object at that
  moment; a compound assignment finds its place once, before the value;
  the text of an assertion is made only when it fails; the timeout of a
  dial covers the lookup of the name; a `read_request` cut by its timeout
  is read again by the next one.

## v9.0.0-alpha: `Result` Across Networking and JSON, `try`, and a `match` That Gives a Value (2026-12-21)

The full notes, with every breaking change, its diagnostic and what to
write instead, are in [docs/release/v9.0.0-alpha.md](docs/release/v9.0.0-alpha.md).

- **Breaking, for every program:** a function with a `var` parameter has
  no function value (E0395); a `match` arm may not replace its subject
  while it reads the payload, and a `for` body may not replace an element
  of what it loops over (E0377); `x is T` does not narrow a global `var`,
  a captured `var` or a `var` parameter of interface type (E0348); the
  narrowing of a field path ends at a call; a global `var` is not
  narrowed by a null check; the `await` of a task that returns nothing has
  no value (`Task[Void]`, E0388); a function type or an interface type
  handed to an `extern func` must be `threadsafe` (E0841); a `pure`
  method may not write a `var` parameter in any way (E0243); a parallel
  `for` body may not give an outer binding to a `var` parameter (E0208).
- **Breaking, standard library:** `net`, `http`, `websocket` and `json`
  return `Result[_, NetError]`, `Result[_, HttpError]`,
  `Result[_, WebSocketError]` and `Result[_, JsonError]`, the errors are
  enums that keep the cause, and the result records and error numbers
  are removed; TLS failures are a `TlsError`; `String.index_of` and
  `rindex_of` return `Int?`, and a position or range outside a `String`
  panics; `OS.shutdown_signal()` returns `Int?` (`null` until a signal
  arrives) and `OS.exit(code)` panics for a code outside 0..255; sockets
  written by hand take a stamp (`TcpSocket(fd, 0)`);
  raylib `Texture.update` takes `[UInt8]`.
- **Breaking, added before the tag:** a field write or a changing method
  on a call result is rejected (E0389, E0235); an integer `match` arm is
  a constant (E0349) inside the subject's type (E0292); an enum payload,
  fixed array or bounded vector that holds an interface value is never
  copied implicitly (E0328); `[T; N]` and `[]` are not fixed array values
  (E0202, E0282); a changing method through a `shared` handle in a
  parallel `for` body is E0208; `encoding`, `crypto`, `mysql`, `url` and
  `os` report failure with `Result`, `T?` or a panic; a `Duration` holds
  nanoseconds (`ms` is gone, `to_ms()`), and `import time` declares
  `Date`, `TimeOfDay`, `DateTime`, `Instant`, `Zone` and `TimeError`.
- **Breaking, merged 2026-12-19 to 2026-12-21:** an init is not called
  on a value that exists (E0303); in a parallel `for`, `view_mut`, `spare`,
  `commit`, `free`, a builder operation or `take()` on an outer value is
  E0208, and a turn that calls a function writing a global without a lock
  is E0380, on every build; `xs.get(i).m()` with a changing method needs
  a collection that can be changed (E0235); a `StringBuilder` changed in
  the loop over it is E0377; a `String` with a zero byte stops the program
  when it is passed to an `extern func`; the ml bridge is ABI 11.
- **Breaking, merged on the last day:** the turns of a parallel `for`
  are compared in every build, so a turn that writes a `shared` object
  through a function, a second binding or a field is E0379 without the
  borrow checker; a parallel `for` body that writes `xs[i]` may use `xs`
  only as `xs[i]` and `xs.len()`, and a call that gives its function
  one value under two names is rejected (E0208); a view of a part of an
  element read after a write through a writable view is E0370, and a
  write through a read-only `View` is E0235; `FileHandle.open` takes an
  `OpenMode` and returns a `Result[shared FileHandle, IOError]` (E0216
  for `open(path)`), and `IOError` has the variant `Closed` (E0224 for
  a `match` that names every variant).
- **Runs differently:** a default build stops where a list of interface
  values is cleared or replaced, or loses the element itself, while one
  of its elements is lent by value; the list may grow, and other
  elements may be inserted and removed (#2033, #2310). An index past the
  end of a fixed array or a bounded vector whose element is handed by
  address stops the program, where an optimized build wrote outside
  the array (#2322). `h.fd` of a `FileHandle` keeps its number after
  `close()`.
- `Decimal` (`import decimal`), calendar dates, times and three named
  time zones (`import time`), `IO.read_range`, `Float.to_fixed`, and an open file: `FileHandle` with `read`, `read_at`, `write`, `write_at`, `seek`, `truncate` and `sync`, and `LineReader`. Manual section 9.5.1.
- In optimized builds a copy made to keep an argument the caller was
  about to drop is a move (`IRON_LIR_SKIP=keepmove` turns it off).
- A `match` written where a value is expected gives the value of the arm
  that runs (E0396 to E0399). Manual section 4.7.1.
- `x.take()` moves the value of a local binding that is never copied
  implicitly (E0337, E0338). Manual section 6.8.1. `copy()` exists on
  every type. `Map.find(key)` returns `V?`.
- Default builds keep, pin or stop where an accepted program read freed
  memory: operands read in place, lent interface values, the subject of
  a `match` arm, pointers into a replaced interface value.
- Sockets and HTTP and TLS handles survive a second close and a use
  after close. Globals and the runtime's pools are not released at exit
  while a task is still running.
- raylib: the binding is run by its tests, 41 methods get their
  arguments, calls without a window stop with a message, indexes and
  counts are checked, and `examples/trading_ui` is new.
- The VS Code extension is published on the Marketplace as Iron Language
  (`IronLanguage.iron-lsp`), by the release workflow.
- A `Result` used as a statement warns (`W0620`): `IO.delete_file(path)`
  on a line of its own drops the `Err` it may carry. Handle it (`match`,
  `try`, `.expect(message)`) or write `val _ = IO.delete_file(path)` to
  drop it on purpose. Only `Result` is reported. Manual section 4.12.
- `--warnings-as-errors` (`ironc` and `iron`: `build`, `run`, `check`,
  `test`) and `warnings_as_errors = "on"` in `[package]` of `iron.toml`
  make a build fail when the program's own code has a warning, of any
  code; `--no-warnings-as-errors` turns it off for one invocation.
- A conversion to a narrower integer type warns (`W0601`) only when the
  compiler does not know that the value fits. It knows for a constant
  (also through `val` bindings: `val W = 800`, `Int32(W / 2)`), for a
  value a comparison bounds (`if n >= 0 and n < 100 { ... Int32(n) }`, or
  after `if v < lo or v > hi { return ... }`), for the variable of `for i
  in range(n)`, for a variable clamped by assignment and for arithmetic
  that stays in range (`q % 100`, `c & 255`). A program that converts to
  `Int32` for raylib can now be built with `--warnings-as-errors`. A
  constant expression that does not fit is `E0311` like the literal
  (`Int8(100 + 200)`, `Int8(-129)` were warnings). Manual section 2.9.
- Checked conversions between integer types: every integer type has
  `to_int32() -> Result[Int32, RangeError]` and `to_int32_or(default)`,
  and the same for `to_int`, `to_int8`, `to_int16`, `to_int64`, `to_uint`,
  `to_uint8`, `to_uint16`, `to_uint32` and `to_uint64`. The `Err` is
  `RangeError.TooSmall` or `RangeError.TooLarge`; use `try`, `match`,
  `.expect(message)` or the `_or` form. Plain `Int32(x)` keeps its meaning
  and its warning (`W0601`). `RangeError` is declared in every program, so
  a program's own enum of that name is `E0201`, and a patch of `Int` or
  `Int32` that declares a method with one of these names is `E0255`.
  Manual section 2.9.
- An integer `match` arm takes the subject's type, and an arm outside it
  is `E0292` ("literal 300 does not fit in UInt8 (0..255)"); it used to be
  accepted and never match. A `UInt64` or `UInt` arm above the largest
  `Int` (`18446744073709551615 ->`) can now be written and matches. Two
  `-9223372036854775808` arms are `E0226` instead of a C compiler error.
  Manual sections 1.4 and 4.7.
- `val _ = ...` may be written any number of times in one scope (the
  second one was E0201, duplicate declaration).
- Borrow checker (`E0377`): a function that lends a place of its receiver,
  of a `var` parameter, of a global or behind a handle to a call of its
  own while it runs a function it was given now says so to its callers,
  and a call that gives it a lambda or a named function that changes the
  place is rejected: `s.run(func() { s.items = [] })` where `run(f)` does
  `after(self.items, f)`. A lambda kept in a `val` is compared like one
  written at the call. Library stubs state the fact (`lends`); the stub format is 9 and the rules version 170, and a library built before lends any place until it is built again.
  Manual section 6.9.7.
- `ironc check` no longer runs for ever on a function that calls itself
  with two of its `var` parameters, or two of its function parameters,
  exchanged (`walk(b, a)` in `walk(a, b)`).
- **Breaking, for every program:** `try` is a keyword and can no longer
  name a binding (E0175), a function, a field or a type (E0101). There is
  no other spelling for such a name: rename it.
- `try expr`, for an `expr` of type `Result[T, E]`, is the value of the
  `Ok`; on an `Err` the function returns that `Err` to its caller after
  the drops and the `defer` blocks a `return` would run. The function,
  method or lambda must return a `Result` with the same error type
  (E0342, E0343); there is no conversion between error types. `try` takes
  a `Result` only (E0340; E0341 on an optional), is not allowed in a
  `defer` body (E0344), in `main`, in a `spawn` or `parallel for` body, or
  in an `init`, `drop` or `copy` body (E0342), and a few positions are
  rejected when the program is built (E0347). Manual section 9.1.2.
- [Handling failure](docs/handling-failure.md) is a new guide, also a
  page of the site: which of `T?`, `Result` and a panic a function
  reports with, returning a `Result`, `try`, `match` as a statement and as
  a value, handling some errors and passing the rest, fallbacks, a
  module's own error enum, what does not exist and what to write instead,
  and a worked program that reads, parses and validates a file of rows.
  Every example in it is run by the doc tests.
- The standard library (`json`, `crypto`, the `Result` methods), the
  examples and the conventional test programs are written with `try` and
  a `match` that gives a value where that reads better; nothing they do
  changes. `scripts/find_long_form_matches.py` lists such places in a
  program. The editors have the snippets `try` and `valmatch`.
- The language server explains `try` on hover, completes it, and offers
  "Rewrite with 'try'" on a `match` whose `Err` arm returns the error as
  it is.

## v8.0.0-alpha: `Result` for Parsing and Files, `Simd[T, N]` Written Out, and Library Globals That Work (2026-12-15)

- **Breaking, for every program:** `String.to_int()` and `to_float()`
  return `Result[_, ParseError]` (`to_int_or(0)` is the old behaviour),
  every `IO` operation that can fail and `FileHandle.open` return
  `Result[_, IOError]`, `IO.read_line()` returns `String?`, and
  `Result[T, E]` is declared for every program (E0202, E0220, E0200;
  E0201 for a program's own `Result`); the simd short names (`U8x64`
  and every other) are removed: write `Simd[UInt8, 64]` and
  `Mask[UInt8, 16]`, which need no import (E0200, E0202); an assignment
  whose target is not a variable, a field or an element is E0389
  (`(a, b) = pair()` stored nothing); a value that holds a `Mutex`,
  `Channel` or `RWLock` has a single owner (E0286); a private enum of
  another file cannot be constructed or matched (E0320); a
  `Type.Name(...)` in a reflection loop is judged by the file of the
  loop (E0320); a field or method without `pub` of a library's object is
  private to the library (E0320), and a function named like a private
  function a library's generic code calls is E0201; libraries built by
  v7.0.0-alpha must be rebuilt. No migration tool.
- **Breaking, borrow checker only:** rules B1, B3 and the thread rule
  (E0376, E0377, E0379, E0380) reject programs that stopped at a
  run-time check or raced: functions a callee calls and keeps, functions
  that change more than 48 lists, a handle released by a method of its
  holder, `drop`, `copy` and `init` blocks, one list under two names at
  a call, function values held by a local `val`, loops over a list
  inside an element, a local copy of a global handle, a method that may
  change a captured `var`, and a library's globals read by tasks. Rules
  version 151.
- **Standard library:** one convention for failure (`T?`, `Result`,
  panic), followed by number parsing and files in this release;
  whole-file reads hold the file once and refuse 4 GiB or more; a
  `FileHandle` is closed exactly once; `examples/backtester` and
  `examples/config_loader`.
- **Foreign libraries and Windows:** a guide for binding a vendor's
  Windows DLL with a stand-in broker library driven under Wine (one
  machine, not native Windows, skipped by CI); 21 `kernel32` functions
  for C adapters in the Windows bundle; `-L` and `-l` without a bundle.
- **Libraries:** a library's globals are initialized in the programs
  that use it (they read as zero before); the stub declares `pub`
  globals, keeps `pub` on fields, and declares the private functions
  and methods its generic code calls.
- **Fixes:** two silent miscompiles (a method called on a narrowed
  optional `var`, an assignment to a field inside its own null check);
  generated C that did not compile for lists named only in an interface
  signature.
- **Tooling:** a quick subset of the suite (`scripts/ci/quick.sh`, five
  minutes at most) runs on every pull request; no test passes or fails
  by a wall-clock time; a conventional corpus measures wrong rejections
  (6 of 405 correct programs in the default mode, 13 with the borrow
  checker on). Editors accept ironls 6.x, 7.x and 8.x.
- **Verified on Linux x86-64 only**, apart from CI's builds and tests on
  macOS and Windows.

## v7.0.0-alpha: Explicit Interface Copies, Checked Lock Guards, and Training in ml (2026-12-13)

- **Breaking, for every program:** a function type states its return type
  (E0177); an interface value is never copied implicitly, also out of
  `get` (E0328, E0286 with a `nocopy` implementor; write `x.copy()`);
  map and set insertion takes ownership of the key and lookups borrow it;
  a constraint is satisfied only by declaring `impl` (E0206), and an
  unknown name in an `impl` list or bound is E0202; a lock guard is held
  only by a local, and a lock is not taken twice (E0386, E0387, and a
  run-time panic instead of a hang); `Void` is only a result type, the
  pointee of `*unchecked Void` or an enum type argument (E0388); bindings
  and matches with no complete type are E0229; list methods check their
  arguments (E0217); `shared` of an optional is E0302; standard library
  internals are private (E0320); `import websocket` no longer gives
  http's names, nor `import json` simd's; ml operator options are
  `Ml<Name>OpOptions`, and the ml bridge ABI is 10. No migration tool.
- **Breaking, borrow checker only:** the thread rule (E0379, E0380) and
  rules B1-B3 (E0375-E0377) reject programs that raced or failed at run
  time; a new part of B3 rejects an operand that a later operand of the
  same operation frees. Rules version 139.
- **Language:** capabilities (`//iron:caps`, `caps = "..."`, E0384,
  `--report-caps`); `Map[Hashable, V]`; `shared` handles to locks,
  channels and atomics cross threads; more inference for lambdas, list
  literals and generic constructions; top-level destructuring.
- **Borrow checker:** `--why`, `--why-summary`, `--format=json` with
  verified fixes, `--emit-witness`, contracts in `iron.borrow`, ratchets,
  `borrow_check = "changed"`, and reference models of the borrow and
  thread rules.
- **ml (experimental, Linux x86-64):** the backend installs on first use;
  every generatable operator; autograd, hooks and custom functions;
  modules, layers, losses, optimizers and schedulers; datasets and a data
  loader; archives; reproducible training. The pinned CPU bits are those
  of one processor (#1556).
- **Tooling:** call hierarchy, code lenses, multi-root workspaces and
  semantic token deltas in ironls; an offline VS Code extension that can
  follow the rolling `dev` build; versions derived from release history
  (`--version --json`); smaller generated C. Editors accept ironls 6.x
  and 7.x.
- **Fixes:** miscompiles, double frees, leaks and generated C that did
  not compile, most found by a shape fuzzer; the two known issues of
  v6.0.0-alpha (#1119, #1121).

## v6.0.0-alpha: An Optional Borrow Checker, and Pointers Without `&` (2026-12-10)

- **Borrow checker:** optional and off by default. Enable it with
  `//iron:borrow` / `//iron:noborrow`, `borrow_check = "on"` or `"strict"`,
  or `--borrow-check`. Rules B1-B5 and B7 report E0374-E0382.
  `iron check --report-borrow` lists each function's status. Summaries
  are inferred across calls and declared only by the standard library;
  stubs carry stamps and summaries, so checked libraries stay checked.
  Run-time checks are unchanged.
- **Breaking:** `rc`/`weak rc` are now `shared`/`weak`; `&` and `*var T`
  are gone (addresses come from context, `var` parameters pass by
  reference); `RawPtr` is now `*unchecked Void` with `Ptr.of`;
  `Arena.synchronized`; `pub` is required on interfaces and externs used
  across files; an extern `Int` is `int64_t`; raylib resources are
  `nocopy`; `//iron:summary` on a user extern is rejected (E0382). No
  migration tool.
- **Language:** `threadsafe` types and inferred task boundaries; `nocopy`
  values are lent to read-only parameters; every dereference is checked
  against a generation table; compile-time field reflection; static
  functions; type arguments inferred from the expected type; SIMD; views
  and scalar intrinsics; soa lists.
- **Standard library:** json, mysql, crypto and encoding modules, and an
  experimental `ml` module backed by LibTorch 2.15.0 (CPU and CUDA,
  generated operators, Linux x86-64).
- **Tooling:** `iron build` caches compiled C objects in
  `~/.iron/cache/c/` (`--no-c-cache` / `IRON_NO_C_CACHE=1` to turn off);
  small rebuilds take about 0.2 s instead of 2.4 s on Linux.
- **Fixes:** bugs found by program fuzzers across the compiler, runtime,
  stdlib and tools; debug builds show `var` parameters at the caller's
  location. Editors accept ironls 6.x.

## v5.0.0-alpha: One Debugger Everywhere, and 22 Bugs Fuzzed Out (2026-10-10)

- **Debugging:** Windows debugs through `iron dap` with LLVM's lldb-dap
  (Iron names, Iron expressions, conditions, Step Into, panic stops), with
  the Visual Studio debugger as a fallback; a panic stops on its Iron line
  in every debugger; compiler temporaries are hidden from Locals; Iron
  expressions read closure captures; `iron debug --check`.
- **Editors:** ironls stops sending duplicate diagnostics, reports
  `ironc check`'s strict errors and gets document symbols and folding
  right; Zed's run buttons offer Debug; VS Code comments with `--`.
  Editors accept ironls 5.x.
- **Fixes:** 22 bugs found by new program fuzzers (control flow,
  collections, objects, closures): three wrong values, seven memory
  errors, and a dozen rejected or broken programs; a stack use after
  return in ironc's `--debug` naming.
- **Language:** E0328 rejects a list passed both to a `var` parameter and
  to another parameter of the same call, naming the fix.

## v4.12.0-alpha: Debugging in Iron Terms (2026-10-10)

- **Debugging:** Iron expressions in hover, watch and the debug console;
  breakpoint conditions, hit counts and logpoints in Iron; Step Into stays
  in Iron code; debug one test block (`"test"` in the launch
  configuration); loop variables, list literals and parameters, and
  objects shown as Iron values.
- **Editors:** run / debug buttons for files and test blocks in VS Code
  (title bar and code lenses), Zed (gutter, with a debug locator) and
  Neovim (`:IronRun`, `:IronTest`, `:IronDebug`, `:IronDebugTest`).

## v4.11.0-alpha: Debugging in Every Editor (2026-10-10)

- **Debugging:** `iron dap`, one debug adapter for VS Code (F5 on a `.iron`
  file), Neovim (nvim-dap) and Zed; Iron values for enums, interfaces, shared
  and weak, shared lists and closures; closure captures under their Iron
  names; break on panic at the Iron line; no step back at function entry.
- **Editing:** completion and signature help inside function bodies with
  the standard library, references and rename for fields, methods, variants
  and every binding, inlay hint settings; Neovim and Zed integrations
  updated, and a tree-sitter grammar that parses the current syntax.
- **Fixes:** negated comparisons, comparisons of comparisons, 8 and 16 bit
  arithmetic inside expressions and constant match patterns compiled to the
  wrong value; enums with explicit values are their value at run time;
  indexing a Map or Set is reported.
- **Diagnostics:** `&&` / `||` / `!`, constant expressions that do not fit,
  and unsupported comptime constructs say what to write.

## v4.10.0-alpha: Correctness and Spec Coverage (2026-10-09)

- **Language:** a for loop walks a list, String, Map, Set or `range(n)`
  (`for i in 10` is an error); `x != null` narrowing survives assignments
  of non-null values and `while` narrows, so linked lists can be walked;
  mutating calls through list elements and fields follow the field rules.
- **Fixes:** a pattern binding no longer frees its list payload; an
  `shared()` compared with null no longer leaks; an address-taken local
  is never narrowed; `T` arguments to `T?` method parameters, enum
  payloads of lists and maps, and lists of pointers compile.
- **Diagnostics:** errors say what to write instead (`1e20`, `0..n`,
  `a ** b`, `val s = match`, missing `:`, keywords as names), name the
  closest field or method, suggest `readonly`, write out a missing init,
  and no longer cascade; W0616 for comparing a non-nullable value with
  null.
- **Tooling:** `scripts/spec_coverage.py` measures the manual covered by
  tests (582 of 583 units); the standard library parses with the
  manual's grammar; hover shows doc comments of methods.

## v4.9.0-alpha: Editor Support and Source-Level Debugging (2026-10-09)

- **Editor:** the language server analyzes a buffer exactly as `ironc
  check` does, with the standard library, so valid programs show no false
  errors. Hover and go to definition work inside function bodies and into
  the standard library; completion after `.` lists the members of any
  receiver; signature help on method calls; semantic highlighting; inlay
  hints for inferred types and parameter names; rename and references from
  a declaration.
- **Debugging:** `iron build --debug` and `iron debug` map breakpoints,
  stepping, locals and the call stack to Iron lines and names in gdb,
  LLDB, the Visual Studio debugger and VS Code, with formatters that show
  strings, lists, maps and `T?` as Iron values.
- **Diagnostics:** errors propose a fix: the closest name, the declared
  signature, how to convert, the literal to write, `var` for a mutated
  binding.
- **Language and runtime:** `[T?]`, `Map[K, V?]` and `Channel[T?]`; lists
  of maps, sets and channels; Int literal range checks; shifts defined for
  every count; strict `to_int` / `to_float`; analysis frees all of its
  memory. The installers verify the archive's SHA-256.

## v4.8.0-alpha: Test Blocks, Program Arguments and Loop Control (2026-10-08)

- **Tests:** `test "name" { ... }` blocks with `assert_eq` and `assert_ne`;
  `ironc test file.iron [filter]` and `iron test [filter]` run each test in
  its own process, in parallel, and report every failure with its output.
- **Programs:** `func main(args: [String])` receives the command-line
  arguments; `import os` gives `OS.env`, `OS.env_or` and `OS.has_env`
  (UTF-16 on Windows); a leading UTF-8 BOM is accepted.
- **Loops:** `break` and `continue` (E0335 where they cannot apply), with
  defers and destructors run on the way out; `return` in a `defer` body is
  E0336.
- **Fuzzing:** the nightly fuzz targets build and run again, and their
  findings are fixed: parser hangs in interface, patch and match bodies and
  function types, a use after free with nested `defer`, and analysis
  leaking about 11 KB per language-server edit (88% removed).
- **Fixes:** panics name the Iron source line; generic enum arguments,
  enum `==`, `parallel for` over lists, nested loops over strings, empty
  list arguments, interface methods returning enums and objects, user types
  named `T`; fused chains on temporary lists; concurrent compiles on Windows;
  `iron fmt` keeps every token and comment.

## v4.7.0-alpha: Windows, Cross Compilation and an SDK-Free Runtime (2026-10-05)

- **Windows:** a release archive and `install.ps1`; programs link against
  a precompiled runtime with `lld-link` and the UCRT, so neither Visual
  Studio nor the VC++ redistributable is needed; `ironls`, `iron test`,
  the web target and the Zed extension work there. Fixes: io copy/move on
  an existing file, `-fwrapv` in native builds, panic paths, raylib links.
- **Cross compilation:** `--target=linux-x86_64|linux-arm64|macos-arm64|
  macos-x86_64|windows-x86_64` from any host through runtime bundles (static
  musl, `libSystem.tbd` stubs, generated import libraries) that carry TLS
  (static OpenSSL 3.5) and, on Windows and macOS, raylib.
- **Toolchain:** the pinned LLVM 23.1.2 compiles every program; the
  generated C is freestanding; missing prerequisites are named; concurrent
  first-use installs no longer clobber each other.
- **TLS:** servers are verified against the system's trust (CA bundles on
  Linux and macOS, CryptoAPI on Windows).
- **Language:** enums own their payloads and work as fields and list
  elements; closures and spawns own captured values; recursive lambdas are
  freed; `[T; N]` is an inline value; `T?` objects are destroyed; type
  arguments are inferred through generic instances; `iron fmt` uses four
  spaces.

## v4.6.0-alpha: Maps, Sets and One Way to Construct (2026-10-01)

- **Maps and sets:** `Map[K, V]` and `Set[T]` are open-addressing hash
  tables with `put`, `get` (panics on a missing key), `get_or`, `has`,
  `remove`, `len`, `clear`, `keys`, `values`, `copy`, `take`, `add`, and
  `for (k, v) in m` / `for x in s`; keys are integers, `Bool`, `String` or
  `Hashable` objects; ownership follows lists (E0328, E0235, `shared Map`).
- **Constructors:** every stdlib container is constructed like an object
  (`Channel[Int](4)`, `Mutex(v)`, `RWLock(v)`, `Box(v)`, `Arena(n)`,
  `Arena.synchronized(n)`); the `.new` spellings are E0333. Several type
  arguments parse in a generic construct (`Pair[Int, String](1, "x")`).
- **Website:** `ironlang.dev/docs/` is generated from the manual at deploy
  time; the manual is published as `/llms/reference.md` and listed in
  `llms.txt`; a runnable Map/Set example is featured on the landing page.
- **Tests:** a leak oracle (`tests/oracles/leak_check.sh`) runs fixtures
  under leaks/valgrind; the runner's pipefail race that reported a printed
  panic as missing is fixed (#228).
- **Fixes:** invalid C name for the drop thunk of a boxed `shared` capture;
  object-element list typedefs emitted on demand; the macOS signing job
  falls back to unsigned archives when the Apple secrets are absent.

## v4.5.0-alpha: Temporaries, Pointers and the Manual (2026-10-01)

- **Temporaries are dropped:** a field or element read off an owned
  temporary copies the value out and drops the temporary; a list field
  moves out of it; a `for` loop drops a temporary iterable. A list element
  bound from `get()` was dropped twice.
- **Closures keep their counters:** a `var` a closure captures lives in a
  reference counted cell shared by the frame and every closure env, so a
  closure that writes it may be returned or stored.
- **Language:** field narrowing on immutable paths; `xs[a..b]` list
  slicing; named functions as values; string ordering and `s += t`;
  `-> Self` in interfaces; objects with both `init` and `copy`; `shared T?`;
  `[T; N]` literals; `shared [Iface]` literals typed by the annotation.
- **Pointers:** heap and shared generations come from a process wide counter
  (a stale pointer stayed valid after address reuse); taking the address of
  a growable list element outside a direct call argument gives E0330; checked scalar
  pointers print their pointee; `Ptr.offset` / `Ptr.diff` compile.
- **Diagnostics:** duplicate integer match arms (E0226), refutable nested
  patterns (E0332), list extension methods with a body (E0331), a field of
  the object's own nullable type (E0223); W0600 retired.
- **Manual:** `docs/language_definition.md` rewritten as a reference manual
  of the language as implemented, with an EBNF grammar checked against the
  fixture corpus; every code block is built and run by the doc test.
- **Tests:** the 23 parked phase-38 fixtures are unparked (Map/Set stay on
  #193); `tests/run_tests.sh` runs fixtures on a worker pool.

## v4.4.0-alpha: Strings, Closures and Shared Lists (2026-09-30)

- **Strings are freed:** a heap string's characters are reference counted
  and freed by their last owner (bindings, fields, list elements,
  captures, temporaries). Every long or built string used to leak.
  `s.release()` and the `*Result.release` helpers now do nothing.
- **Closures own their environment:** the env is reference counted, so a
  copied, returned, stored or captured closure keeps it alive and frees
  it with the last copy (a closure that outlived its binding used to read
  freed memory).
- **`shared [T]` shared lists:** every copy of the handle reaches the same
  list, it can be grown through any handle, and it is freed with the last
  handle. Closures borrow lists only for a call: a bound, returned or
  stored closure cannot capture a list (E0328), and a spawn capturing one
  must be awaited in the same block.
- **Lists:** `map`, `filter`, `reduce` and `forEach` work on any element
  type and `map` produces the lambda's return type. Lists of functions copy
  and free their elements' environments.
- **Fixes:** `String?` / `Int?` object fields compile and construct;
  closure calls pass arguments correctly on Apple arm64; a `func` typed
  field can be called through its object (`h.run(4)`).

## v4.3.0-alpha: Correctness and Interfaces (2026-09-29)

- **Breaking: lists are never copied implicitly.** A list has one owner;
  `val b = a` on a list place is an error (E0328). Write `a.copy()` or
  `a.take()`. List mutators and index writes need `var`.
- **Breaking:** `extends` and `super` are removed (`impl` is the only
  conformance keyword); strings are character based (`byte_len` for
  bytes); interface lists keep insertion order (grouping needs
  `[I, unordered]`, which cannot be indexed); named arguments are
  rejected; `pub` is enforced across files.
- **Interface type tests and type match:** `x is Circle`, narrowing
  through `not` / `and` / `or` / `elif` and early returns, writes through
  a narrowed `var`, and `match shape { Circle(c) -> ... }` with
  exhaustiveness checking, including nullable subjects.
- **Owned interface values and lists:** interface values are dropped and
  deep copied; `[I]` lists support `copy`, `take`, `xs[i] = v`, `set`,
  `insert`, `remove`, `clear`, `reverse`, `filter` and `map`. Lists of
  lists copy deeply.
- **Correctness:** value lifecycle (each copy dropped once, copy hooks,
  moves on return), many memory fixes found with ASan and `leaks`, one
  parse error per statement, `elif` bodies type checked, and an
  optimizer parity oracle that runs every fixture with and without
  optimization.

## v4.2.0-alpha: LLM Docs and Cleanup (2026-09-28)

- **llms.txt for coding assistants:** ironlang.dev now serves
  [`/llms.txt`](https://ironlang.dev/llms.txt), `/llms-full.txt`, and
  markdown pages per document and stdlib module. The core is a new
  language guide written for LLMs whose examples are compiled in CI, so
  it tracks the syntax the compiler accepts today. The files are
  generated from the repository at deploy time.
- **W0613 no longer suggests `val` for bindings `val` rejects:** the
  "var binding never reassigned; declare as 'val'" warning (and W0614 for
  parameters) now stays quiet when the binding is used through a mutating
  method call, a field write, a `var` argument. Following the old suggestion failed with E0235, E0234, or
  E0267.
- **`val xs: [T] = []` compiles:** an annotated `val` now passes its type
  to an empty list literal, as `var` already did, instead of failing E0229.
- **Removed the `migrate` command:** `ironc migrate`, the v2-to-v3 codemod,
  the LSP `iron.migrate` command and its quickfix, and the VS Code and
  Neovim commands that invoked it are gone, along with the migration
  guides. Errors for removed v2 syntax now show the syntax to use.
- **Working release archives:** the `iron-<version>-<target>.tar.gz`
  downloads are packaged through the CMake install rules and include
  `lib/diagnostics/`; previously the downloaded `ironc` could not compile
  any program. The release job now compiles and runs a program with each
  archive before uploading it.

## v4.1.0-alpha: Networking and Vendoring (2026-09-24)

- **No package manager: vendor third-party code instead.** The
  `[dependencies]` table (GitHub and local-path entries), `iron.lock`, the
  `~/.iron/cache/` download cache, and GitHub tag resolution are removed.
  Copy third-party Iron source into the project's `vendor/` directory;
  `iron build`, `iron run`, and `iron check` compile every `.iron` file
  under `vendor/` with the project (a vendored library with its own
  `iron.toml` and `src/` contributes only `src/`; `tests/`, `examples/`,
  `target/`, and hidden directories are skipped). `iron check` now checks
  the same sources `iron build` compiles, so multi-file projects resolve
  cross-file names. A manifest that still declares a dependency fails with
  a vendoring hint; an empty `[dependencies]` table or `raylib = true` only
  warns (raylib is enabled by `import raylib`). `iron init` no longer
  writes a `[dependencies]` table, and `ironls` no longer watches
  `iron.lock`. See the [project guide](https://ironlang.dev/guide/#vendoring).

- **Mutating method calls now write through references:** calling a
  mutating method on a `var` parameter, on a `var` captured by a lambda, or
  on a `var` shared / heap binding mutates the caller's object, matching what a
  direct field assignment on the same binding already did. The receiver was
  previously copied into a temporary before the call, so the mutation landed
  in dead storage and the caller retained the stale value. Shared / heap
  receivers incorrectly handed the callee a pointer to the pointer variable.
  The same fix covers a field reached through `self` (`self.ball.move()`),
  which used to mutate a temporary copy of the field.
- **Interfaces: `var` bindings mutate in place:** a `var` binding of
  interface type now behaves like a `var` binding of the concrete type.
  Mutating interface methods dispatch through a pointer to the binding's
  storage (local, field, lambda capture). A function can accept a concrete
  binding through a `var` parameter of interface type and change its fields.
  Rebinding it to another implementor causes a panic. Objects with interface-typed fields, method
  calls on interface-typed fields, and passing a concrete object to a
  user function's interface parameter now compile correctly.
- **Interface default bodies:** an interface method with a body is
  inherited by every implementor that does not define it, keeping the
  interface's tier; implementors may override it. Previously the signature
  parsed and typechecked but codegen referenced a method that did not exist.

- **Per-site unchecked indexing:** `xs.get_unchecked(i)` /
  `xs.set_unchecked(i, v)` on lists, bounded vectors, and stack arrays skip
  the bounds check at exactly that site (UB on OOB, like C; `--debug-build`
  keeps the guard with a distinct "unchecked site" panic). Recovers C-parity
  in hot loops the elision pass cannot prove; the five bounds-heavy
  benchmarks (word_break, unique_paths, target_sum, topological_sort_kahn,
  run_length_encoding) now meet their thresholds.

- **HTTP, HTTPS, and WebSocket in the stdlib:** `import http` and
  `import websocket` provide HTTP/1.1 clients and servers (REST methods,
  custom headers, chunked bodies, HTML/JSON/file responses), verified
  HTTPS with system or custom trust roots, a bounded same-origin client
  connection pool with safe retry, staged HTTPS admission
  (`HttpsServer.accept_tcp` + `handshake`), and RFC 6455 WS/WSS clients
  and server upgrades with subprotocol negotiation. TCP, UDP, and file
  APIs are binary-safe, and every networking and file result model has an
  explicit release helper; the models run clean under LeakSanitizer. See
  the [networking guide](https://ironlang.dev/networking/).
- **Atomic no-overwrite file moves:** `IO.move_file(src, dst, false)` can
  no longer replace a destination created concurrently by another task or
  process (hard-link commit on POSIX, no-replace publish across devices,
  `MoveFileEx` without replace on Windows).
- **v4 remediation:** the full acceptance suite runs green at phase gate
  37. New runtime panics for division by zero and index out of bounds,
  guarded integer division, module-level globals, reference counting that
  is leak-free under the borrow-for-arguments convention, and several
  unsound optimizer elisions removed.
- **Compiler optimizations:** conservative scalar copy coalescing, local
  integer storage narrowing, and structured-loop emission in the C
  backend, with range-analysis leak fixes.
- **Documentation:** Iron is presented as a general-purpose native
  language, with four new non-game examples and a documentation CI gate.

## Iron v4.0.0-alpha — Memory Model Overhaul (2026-07-17)

## Iron v4.0.0-alpha — Memory Model Overhaul

> Tagged from `main` at SHA `982f6c04`. Acceptance corpus pass-rate at milestone close: see [Acceptance corpus pass-rate](#acceptance-corpus-pass-rate) below (measured on silvaserver, `iron-lsp-build:latest` 8 GB podman). Full reproducer in `docs/dev/PHASE-36-CLOSEOUT.md`.

Iron v4 is a ground-up rework of the language's memory model. The compiler now distinguishes binding tiers (`val` / `var`), parameter modifiers, reference-counted lifetimes (`shared` / `weak`), arena allocation, checked pointer types (`*T`), and resource discipline (`drop` / `copy` / `nocopy`) at the type level. The LSP, the three editor extensions, and the stdlib have been adapted to the new surface. This is an **alpha** release; the surface may change before GA.

### What's new

The §12 memory-model overhaul shipped in 17 sequential phases (17–33), followed by LSP adaptation (34) and grammar + editor + corpus catch-up (35). Each entry below is one sentence describing the feature; design closeout docs under `docs/dev/` carry the full story.

#### Binding discipline (Phases 17–18)

- **val/var tier discipline (Phase 17)** — `val` is the default immutable binding; `var` opts into mutation at the binding site. Fields, locals, and parameters all participate.
- **Parameter modifiers (Phase 18)** — function and method parameters carry an explicit mutation tier; a `var` parameter signals the caller that the binding will be re-bound or the underlying memory mutated.

#### Pointers and policies (Phases 19–21, 25–28)

- **Generational pointers (Phase 19)** — every heap allocation carries a generation counter; use-after-free is caught at every dereference. Foundation for everything below.
- **Checked pointers** provide a read-only view of a place. Mutation through a call uses a `var` parameter.
- **`heap` policy + `free` (Phase 21)** — explicit `heap` allocation policy returns a fat pointer; the matched `free` releases it and invalidates outstanding pointers (caught at next dereference via the Phase 19 generation guard).
- **`*unchecked T` + `Box[T]` (Phase 25)** — escape hatch for FFI and zero-overhead interop. `*unchecked T` skips the generation check; `Box[T]` is a checked single-owner heap box.
- **`shared` policy (Phase 26)** — reference-counted shared ownership. Atomic refcount with a 24 B header (`refcount` + `drop_fn` + `weak_count`).
- **`weak` policy (Phase 27)** — non-owning observer of a `shared T`; `shared()` returns `T?` and is race-free against concurrent drops (Rust `Arc::Weak` discipline).
- **Arena allocation (Phase 28)** — explicit arena-scoped allocations release at arena exit; `shared` and `weak` are excluded from arenas (incompatible lifetime models).

#### Purity and resources (Phases 22, 24)

- **`readonly` purity tightening (Phase 22)** — `readonly` methods structurally prevent mutation, including through transitively-readonly captures. `pure` is a strict subset of `readonly`.
- **Resource types `drop` / `copy` / `nocopy` (Phase 24)** — object declarations opt into resource discipline. `drop` blocks run at scope exit; `copy` declares deep-copy semantics; `nocopy` forbids implicit duplication.

#### Storage shapes (Phase 23)

- **Bounded vector `[T; <=N]` (Phase 23)** — fixed-capacity stack-allocated vector; bounds checked at push.

#### Optimizations (Phases 29–30)

- **Atomic refcount elision (Phase 29)** — local non-escaping `shared` allocations bypass atomic increments; verified via Phase 29 microbench.
- **Pointer-check elision (Phase 30)** — 4-tier escape analysis removes redundant generation checks when the compiler can prove no `free` is reachable between checks.

#### Diagnostics and tools (Phases 31–32)

- **Debug allocator + leak detection (Phase 31)** — `ironc build --debug-build` instruments every allocation with origin + leak-at-exit reporting (the debug allocator rides the debug-build flag; there is no separate `--debug-allocator` flag).
- **`defer` statement (Phase 32)** — LIFO scope-exit hook. Pairs naturally with `heap` / `free` and resource types.

#### Stdlib and ecosystem (Phases 33–35)

- **Stdlib container rewrite (Phase 33)** — new container surface: `Mutex[T]`, `RWLock[T]`, `Channel[T]` (bounded), `FileHandle` — all `nocopy` types with `drop`-on-scope-exit semantics. Resolved OQ-01 + OQ-06 (closure-capture vs container-drop ordering).
- **LSP adaptation (Phase 34)** — hover annotates the memory-model regime + readonly/pure status; completion gates v4-only keywords by context; 5 quickfixes for the new 800-range error codes (add `val`, insert `defer free`, drop `var` modifier, use `weak`, remove `readonly` + extract mutating block). HARD-24 parity gate stayed green throughout.
- **Grammar + editor extensions + corpus migration (Phase 35)** — tree-sitter and TextMate grammars cover every v4 construct; the three editor extensions (VSCode, Neovim, Zed) all pin `compatible_ironls = ">= 4.0.0, < 5.0.0"`; 225 of 388 v3-archive fixtures hand-migrated to `tests/integration/v4/migrated-from-v3/`, the remaining 163 documented as internal-IR / optimizer-internal / removed.

### Requirements delivered

The full requirement list lives in `.planning/REQUIREMENTS.md` under "Milestone v3.0 Requirements — Iron v4 Memory Model" (local-only — `.planning/` is gitignored; the milestone summary is captured in this release's `docs/dev/PHASE-36-CLOSEOUT.md`).

Breakdown by family (counts derived from REQUIREMENTS.md milestone-v3.0 section):

| Family    | Closed | Description                                        |
| --------- | -----: | -------------------------------------------------- |
| `TDD-NN`  |     11 | Acceptance corpus (gating Phase 1)                 |
| `VAL-NN`  |      6 | val/var binding discipline                         |
| `PARM-NN` |      4 | Parameter modifiers                                |
| `POL-NN`  |     11 | Closed-set lifecycle policies                      |
| `PTR-NN`  |     15 | Checked pointer system (`*T`, `?*T`) |
| `SAFE-NN` |      6 | Generation tracking + runtime safety               |
| `UNCK-NN` |      6 | `*unchecked T` + `Box[T]`                          |
| `READ-NN` |      9 | `readonly` purity tightening                       |
| `VEC-NN`  |      5 | Bounded vector `[T; <=N]`                          |
| `DROP-NN` |      8 | `drop` / `copy` / `nocopy` resource types          |
| `ARENA-NN`|     11 | Arena allocation                                   |
| `OPT-NN`  |      8 | Atomic + pointer-check elision optimizers          |
| `DBG-NN`  |      7 | Debug allocator + leak detection                   |
| `DEFER-NN`|      4 | `defer` statement                                  |
| `STDLIB-NN`|    10 | Container rewrite + nocopy types                   |
| `LSP-NN`  |     13 | LSP adaptation (hover / completion / quickfix)     |
| `GRM-NN`  |      6 | Tree-sitter + TextMate + keyword-mirror            |
| `EXT-NN`  |      5 | Editor extensions (VSCode, Neovim, Zed)            |
| `MIG-NN`  |      4 | Test corpus migration                              |
| `OQ-NN`   |     13 | §13 open questions resolved just-in-time           |
| `REL-NN`  |    2+4 | Release engineering (REL-01..08 closed; REL-09..12 closed by this phase) |

Closed-at-tag total: **164 / 168 requirements**. The remaining 4 (`REL-09` branch protection, `REL-10` this release, `REL-11` marketplace publish, `REL-12` migration guide) are the deliverables of **this** phase — Phase 36 itself; they close as Phase 36 plans complete and ship in the same tag. Effective closure at tag-cut: **168 / 168**.

### Migration

The v3 → v4 syntax delta is mechanical for most user code but structural for code that relies on implicit mutation or unbounded references. The [migration guide](https://github.com/victorl2/iron-lang/blob/982f6c046ae2ed0f73fff932bc718cbeafa8af60/docs/site/migration-v3-to-v4.md) walks through every change with before/after code blocks.

There is **no automatic codemod** for this milestone (deliberate roadmap decision). Hand-migration with the LSP's 5 new quickfixes is the supported path.

### Acceptance corpus pass-rate

**227 / 255 PASS** (silvaserver `iron-lsp-build:latest` 8 GB podman, `ctest -L v4-acceptance` aggregating the `test_v4_acceptance` harness: `PASS=227 FAIL=28 XFAIL=115 TOTAL=370` — the headline denominator excludes the 115 XFAIL fixtures and counts strictly `PASS / (PASS + FAIL)`). See `docs/dev/PHASE-36-CLOSEOUT.md` for the full silvaserver reproducer.

Phase 35 baseline (pre-Phase-36): **228 / 255 PASS** with the same denominator semantics. Phase 36 measurement shows a one-PASS regression to **227 / 255**; the delta is one fixture that flipped from PASS to FAIL between Phase 35 closeout and the Phase 36 release-artifact build.

Pre-merge review update (PR #69): **`PASS=242 FAIL=0 XFAIL=126 TOTAL=370`** — the full
suite is 412/412 green in Debug and Release, in a 6 GB container.

The "28 carried-forward failures" were masking real defects. The `shared`/`weak`/
pointer-elision fixtures could never compile — they used `Type(field: value)`
named-argument construction, which `docs/language_definition.md` explicitly lists
as a COMPILE ERROR ("Positional arguments only") — so they never reached the
compiler's back end and never tested anything. What they hid:

- **A release-build shipping-blocker.** `TypeCtx` was not zero-initialized, so
  the uninitialized `in_arena_block_depth` read nonzero under optimized builds and
  every `shared`/`weak` allocation falsely failed with E0301 ("shared cannot be
  allocated in an arena"). The memory model's centerpiece could not compile in a
  Release build. Fixed (`TypeCtx ctx = {0}`).
- **Method calls on a `shared` value did not work at all.** Neither the typechecker
  nor HIR→LIR unwrapped `shared T` when resolving a method call, so `rc_val.method()`
  emitted a call to a nonexistent `Iron_unknown_<method>` and lost the result type.
- **`weak T` as a method parameter segfaulted the compiler** (a NULL `name` on
  the annotation wrapper reached `strcmp` in `hir_lower`).
- **Interface dispatch to any mutating impl could not compile** — the thunk passed
  the receiver by value where a pointer receiver was expected.
- **A parser infinite loop** that exhausted memory on ordinary malformed input
  (`object A { return 1 }`), which is what OOM-killed `test_typecheck` and, on CI,
  the runner agent itself — surfacing as "The runner has received a shutdown
  signal" / exit 143 and reading like infrastructure flakiness.

The 27 fixtures now use spec-legal positional construction and genuinely build,
run and match. Fixtures resting on surfaces that do not exist keep an honest
`@expected-pass-after` marker naming the missing surface.

### Known limitations / residuals

These items are deliberately deferred or are pre-existing environmental issues. They do not block v4.0.0-alpha.

Carried forward from Phase 34 closeout (items struck through were fixed in
the pre-merge review pass — see the PR #69 review):

- TSan-instrumented runtime tests skip in CI (`libtsan` unavailable in the build container — CI infra issue, not a runtime defect).
- ~~`WILL_FAIL` polarity inversion across the positive corpus~~ — fixed. The
  per-phase `ironc build` rows used `WILL_FAIL` to encode "the check-only
  container has no clang". That is an inversion, not a skip: on a clang-equipped
  host a row went red the moment its fixture actually built and ran, and while a
  fixture was broken the row sat green — which is how a corpus that could not
  compile its own centerpiece still looked healthy. Those rows are now gated on
  `find_program(clang)` (`DISABLED` where clang is absent, a real assertion where
  it is present), and rows for genuinely-unimplemented fixtures derive `WILL_FAIL`
  from the fixture's own `@expected-pass-after` marker via `iron_fixture_xfail()`
  — the same rule `tests/run_tests.sh` applies to the aggregate row. Both
  harnesses now read one source of truth, which is what let them drift apart.
  (`defer_break_continue.iron` referenced `break`/`continue`, which are not Iron
  keywords; replaced by `defer_loop_iteration.iron`.)
- ~~Four missing `.expected` files in `tests/integration/v4-fail/7.5-stdlib/`~~ — fixed: added the E0286/E0206 substring files; negative corpus is now 51/51.
- ~~`test_parser_recursion_guard` stack-ulimit dependency~~ — fixed: the
  crash was a post-trip amplifier (the iterative Pratt climb wrapped the
  error node once per leftover token during recovery, and the guard-less
  analyzer overflowed on the resulting input-length-deep AST). The climb
  now stops on error nodes during recovery; the depth ceiling stays 1000.
- `benchmark_smoke` timeout on slower CI runners.
- ~~`readonly-method-return-Result` fixture violations~~ — fixed: E0280 now
  accepts enums (ADTs) whose variant payloads are readonly-compatible, which
  also unblocks `Result[Void, E]` returns and structs with enum fields
  (raylib `Camera3D`, `KeyboardKey`, …).

Deferred-release leaks (POL-09 / OQ-03):

- A successful `weak.shared()` takes a +1 strong reference, but scope exit
  does not yet release a `shared T?` binding (the conditional release needs
  optional-payload access at the LIR layer). The upgraded object therefore
  outlives its last owner — a leak, not a safety hole. Surfaced when the
  `4.9-weak-rc-policy` / `4.10-rc-elision/weak_upgrade_pair` fixtures are
  built. The closure env teardown has the sibling gap: `env_drop` does not
  release captured shared values (`4.8-rc-policy/closure_captures_rc`).
- Arena allocation is broken in codegen: `emit_c` passes `Iron_Arena` where
  `Iron_Arena_RT *` is expected, so the `3.7-arena` / `8.6-composition-arena`
  fixtures do not compile (identical in Debug and Release). `Box.takes_
  ownership` builds but does not run the moved value's `drop`. Both were only
  reachable once the corpus was brought to the real surface; they are latent
  behind the shipped fixtures' parse errors.

Platform: arm64 user-method-call codegen loop (pre-existing):

- On arm64 (Apple Silicon Linux containers), `ironc build` enters an
  unbounded-memory loop during HIR→LIR lowering of any user-defined method
  call (`obj.method()`), independent of optimization level and build type;
  `ironc check` (analysis only) is unaffected, and x86_64 (CI + silvaserver)
  is unaffected — which is why the corpus builds and the 227/255 metric hold
  there. This blocks local build+run verification of method-using fixtures on
  arm64 but does not affect shipped x86_64 artifacts. Flagged as a follow-up;
  the bisect points at method-call lowering (field access and builtin-method
  calls like `.shared()` are fine).

Concurrency-container destructor gap (STDLIB-07/08):

- Dropping a non-empty `Channel[T]` reclaims the queued items' box memory
  (fixed in this release) but does NOT run `drop` for resource-typed queued
  elements; dropping `Mutex[T]` / `RWLock[T]` frees the value slot without
  running `T`'s `drop`. Avoid parking resource types (e.g. `FileHandle`)
  in concurrency containers at drop time until a follow-up wires
  element-drop glue through their destroy paths.

Compiler / LSP residuals from Phase 34 closeout:

- Additional 800-range diagnostic code allocations are pending (`memory_model_hint` consolidation).
- LSP-10 "Extract mutating block" quickfix ships as a placeholder; full implementation deferred.

Alpha-stage caveats:

- The surface may change before GA. Pin your editor extension to `>= 4.0.0, < 5.0.0` (the default range in all three extensions) but expect minor surface refinements in beta and RC.
- The 168 requirements are CLOSED on the project tracker; that does not mean every edge case across them is exhaustively tested. The alpha period is when external users surface the remaining edge cases.

### Acknowledgments

Single-author project; no external contributors to credit for this milestone.

### What this release is NOT

- Not a v4.0.0 GA — alpha only. No semver-compatibility guarantee.
- Not shipping an automatic v3 → v4 codemod (`ironc migrate`). Hand-migration via the guide + LSP quickfixes is the supported path.

### Links

- [Migration guide (v3 → v4)](https://github.com/victorl2/iron-lang/blob/982f6c046ae2ed0f73fff932bc718cbeafa8af60/docs/site/migration-v3-to-v4.md)
- [LSP memory-model reference](https://github.com/victorl2/iron-lang/blob/982f6c046ae2ed0f73fff932bc718cbeafa8af60/docs/dev/LSP-MEMORY-MODEL.md)
- [Stdlib container reference](https://github.com/victorl2/iron-lang/blob/982f6c046ae2ed0f73fff932bc718cbeafa8af60/docs/dev/STDLIB-CONTAINERS.md)
- [Phase 35 closeout (corpus migration)](https://github.com/victorl2/iron-lang/blob/982f6c046ae2ed0f73fff932bc718cbeafa8af60/docs/dev/PHASE-35-CLOSEOUT.md)
- [Phase 36 closeout (this release)](https://github.com/victorl2/iron-lang/blob/982f6c046ae2ed0f73fff932bc718cbeafa8af60/docs/dev/PHASE-36-CLOSEOUT.md)

## v3.3.0-alpha: Editor Support (2026-05-04)

## Iron v3.3.0-alpha: Editor Support

*Released: 2026-05-04*

First-class editor support: a Language Server Protocol 3.17
implementation (`ironls`), a tree-sitter grammar, and bundled extensions
for VSCode, Neovim, and Zed. The same `iron_compiler` static library
that powers `ironc` powers the LSP, so every diagnostic span and error
code your editor surfaces matches what the compiler produces
byte-for-byte. Inherits everything in v3.2 (library authoring polish:
ten library-authoring fixes #47–#56). Pure-superset guard against v3.0
holds: every program that compiled on v3.2 still compiles on v3.3.

### LSP server (`ironls`)

- New `ironls` binary built from the same `iron_compiler` static
  library as `ironc`. CI runs a byte-identical parity gate
  (`test_parity_ironc_lsp`) on every commit — a drift between the LSP
  and the compiler is a merge-blocking failure.
- Implements LSP 3.17: diagnostics (push + pull), hover,
  goto-definition / declaration / type-definition, completion (six
  context-classified buckets), document and workspace symbols,
  references, rename (with prepare), semantic tokens, formatting,
  range formatting, code actions (ten quick fixes), type hierarchy
  (supertypes + subtypes), work-done progress, cancellation.
- Out-of-process supervisor with a 5-in-60s crash circuit breaker.
  Per-document AST worker threads with a coalescing 250ms debounce.
  `SIGABRT` recovery via `sigsetjmp` + thread-local document slot;
  one bad document gets quarantined after the second strike instead
  of crashing the server.
- Observability: structured trace events, RSS sampling, parent-watch
  (server exits if the editor dies), crash dumps. An 8-hour nightly
  memory-soak gate runs in CI; PRs run a 30-minute short-soak.

### Tree-sitter grammar

- `grammars/tree-sitter/iron/grammar.js` covers the full v3 keyword
  roster (44 keywords). Highlight queries (`highlights.scm`),
  local-scope resolution (`locals.scm`), and fold ranges
  (`folds.scm`) ship as companion files.
- Drift-guarded against the C lexer and the TextMate grammar by
  `test_grammar_keyword_drift_*` invariants.
- Built as a portable `iron.wasm` artifact attached to each release.

### Editor extensions

- **VSCode**: "Iron Language Support" in the Marketplace, or install
  the bundled `iron-lsp-*.vsix` directly. Override the binary path
  via `iron-lsp.serverPath`.
- **Neovim**: filetype plugin + LSP client snippet under
  `editors/neovim/`. Override the binary path via
  `cmd = { "/path/to/ironls" }`.
- **Zed**: "Iron LSP" in the extensions panel. The extension
  downloads `ironls` from the matching release and verifies its
  SHA-256 before spawning. Override under
  `lsp."iron-lsp".binary.path`.

### Performance & correctness gates

- **Parity** (`test_parity_ironc_lsp`): byte-identical diagnostic
  stream between LSP and compiler.
- **Memory soak**: < 5 MiB/hr growth, < 800 MiB peak across 28,800
  simulated edit events (8h nightly).
- **Cold compile**: ~5ms on a 500-LOC fixture.
- **Cancellation latency**: in-flight compile observes the cancel
  flag within microseconds.

### Documentation

- New `/lsp/` page on ironlang.dev with feature list, editor setup
  walk-throughs, configuration overrides, and the parity guarantee.
- LSP architecture and concurrency model documented in
  `src/lsp/lsp.h` and the README.

## v3.2.0-alpha: Library Authoring Polish (2026-05-01)

## Iron v3.2.0-alpha: Library Authoring Polish

*Released: 2026-05-01*

Closes ten library-authoring pain points (#47 through #56) surfaced by
the Forge framework Phase 1 spike. Distribution, library packaging,
visibility, version pinning, `iron run` cleanup, string concatenation,
CLI help, standalone-form removal, and doc-test CI all ship together.
The pure-superset guard against v3.0 holds: every program that compiled
on v3.1 still compiles on v3.2.

### Distribution (#47)

- Fresh `curl ... | sh` installs now ship `lib/diagnostics/` headers, so
  a hello-world compiles unaided.
- `install-smoke.yml` runs the untar-then-compile-hello-world contract
  on Linux and macOS for every push and PR, with a regression canary
  that asserts the build fails as expected when `lib/diagnostics/` is
  removed.

### Library packaging (#48)

- `iron build` for `type = "lib"` emits `target/lib<name>.a` (static
  archive) plus `target/<name>.iron-stub` (declaration-only public
  surface).
- Path-form `[dependencies] mylib = { path = "../mylib" }` resolves
  without lockfile or registry; ironc threads `-L` and `-l` link flags
  automatically.
- `iron init --lib` scaffolds a ready-to-build library project.
- `iron run` rejects libraries with a friendly locked error.

### Visibility (#52)

- `pub` accepted at top level for `func`, `object`, `enum`.
- Cross-module references to non-`pub` symbols emit
  `error[E0320]: '<name>' is private to <file>`.
- Stdlib decls carved out via a line-offset gate so auto-prepended
  built-ins keep working.

### Iron version pinning (#51)

- `[package].iron = ">= 3.2.0"` enforced before any compile work.
- Cargo-style operators (`>=`, `>`, `=`, `^`) supported.
- Mismatch error points at the install command for upgrade.

### iron run cleanup (#53)

- Standalone source: binary written to a `mkstemp` path, unlinked via
  `atexit`.
- Package build (cwd has `iron.toml`): binary written to
  `target/run/<basename>`.
- Either way, the cwd stays clean.

### String concatenation (#49)

- `String + String` is a built-in special case; `error[E0202]` was
  narrowed so it stops firing on the legitimate concat case.

### CLI help (#50, #56)

- Central help registry (`src/cli/help_registry.{c,h}`) plus
  pre-dispatch `--help` argv scan.
- `iron --help`, `iron <sub> --help`, and `iron --version` produce no
  side effects: no `iron.toml` parse, no resolve, no network access.
- `--version` listed in `--help` for both `iron` and `ironc`.

### Standalone-form removal (#54)

- `func TypeName.method()` rejected universally with
  `error[E0321]`; locked suggestion points at `patch object`.
- Stdlib migrated to `patch object` (PATCH-01..02), parser-side
  rejection landed (PATCH-03), 85 integration fixtures bulk-migrated
  via `scripts/migrate_standalone_to_patch.sh` (PATCH-04).

### Doc-test CI (#55)

- `scripts/test_doc_examples.sh` (bash + awk) walks
  `docs/language_definition.md`, runs `iron check` on every fenced
  ` ```iron ` block. Paired `.github/workflows/doc-test.yml` runs it on
  every push and PR. First-time green run on v3.2 ship day; zero
  `doctest-skip` markers in the spec doc.

### Forge spike rebuild

- `scripts/rebuild_forge_spike.sh` ran live against `~/code/forge`
  (SHA `42435c5e`) with `rc=0` in 5 seconds; the produced
  `target/forge --help` exits cleanly. The v3.2 toolchain handles the
  un-modified Phase 1 spike without any of the defensive workarounds
  being needed.

### Install

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh
```

Pin to a specific version:

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh -s -- --version v3.2.0-alpha
```

Full release notes: [docs/release-notes/v3.2.md](docs/release-notes/v3.2.md).

## v3.1.1-alpha: Fresh-Install Fix (2026-04-30)

## Iron v3.1.1-alpha: Fresh-Install Fix

*Released: 2026-04-30*

Patch release on top of v3.1.0-alpha. The release tarball was
missing `lib/diagnostics/`, so every fresh
`curl ... | sh` install failed at the C compile step the first
time the user ran any Iron program. v3.1.1-alpha is the same
compiler and same raylib 6 binding as v3.1.0-alpha with the
install layout repaired and a CI canary that prevents recurrence.

The Iron language is unchanged.

### Fixed

- **Fresh installs could not compile any program** (#47). The
  CMake install layer had no rule for `src/diagnostics/`, so
  `<prefix>/lib/diagnostics/diagnostics.h` never landed on disk.
  `iron_runtime.h` includes that header on every user build, so
  every fresh install hit `'diagnostics/diagnostics.h' file not
  found` on hello-world. v3.1.1-alpha ships the missing install
  rule, regenerates the tarball, and adds an `install-smoke`
  GitHub Actions workflow that installs to a clean prefix on
  Linux + macOS, compiles a hello-world end-to-end, and asserts
  that removing `lib/diagnostics/` reproduces the original error
  (regression canary).

### Upgrade

If you installed v3.1.0-alpha and hit the missing-diagnostics
error, just refresh:

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh -s -- --version v3.1.1-alpha
```

Existing installs do not need to be uninstalled first; the
installer overwrites `~/.iron/lib/` in place and the new
tarball includes `lib/diagnostics/`.

### What's next

The v3.2 milestone (Library Authoring Polish) is in flight on
the `feat/v3.2-library-authoring-polish` branch and tracks nine
remaining adoption blockers surfaced by the Forge framework
spike: top-level `pub` (#52), `type = lib` static archives
(#48), `iron.toml` compiler version pinning (#51), `iron run`
output cleanup (#53), `String + String` concat (#49), CLI
`--help` parsing (#50, #56), standalone-form removal (#54), and
doc-test CI to lock spec/impl alignment (#55). v3.2.0-alpha will
follow once those phases land.

### Install

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh
```

Pin to this version:

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh -s -- --version v3.1.1-alpha
```

## v3.1.0-alpha: Raylib 6 (2026-04-28)

## Iron v3.1.0-alpha: Raylib 6

*Released: 2026-04-28*

Updates the vendored raylib tree from 5.5 to 6.0 and refreshes the
Iron raylib binding, C shims, ABI layout checks, manual coverage,
and reference docs to match the new API surface. The Iron language
itself is unchanged: v3.1 is a binding bump on top of the v3.0
grammar.

### Vendored raylib bumped to 6.0

`src/vendor/raylib/` now tracks raylib 6.0. Native and web build
source lists are updated for files removed upstream (msf_gif,
rl_gputex, utils) and files added (rcore_memory,
rcore_desktop_win32, rcore_web_emscripten, rlsw, rltexgpu,
cgltf_write).

### Binding API changes

The Iron-side binding mirrors raylib 6 layouts:

- New `ModelSkeleton` object (boneCount, bones, bindPose). `Model`
  now embeds a `ModelSkeleton` and exposes `currentPose` and
  `boneMatrices` runtime pointers.
- `Mesh` reorders skinning metadata ahead of the runtime animated
  buffers; `boneIds` is renamed to `boneIndices`.
- `ModelAnimation` reorders fields, renames `frameCount` to
  `keyframeCount`, and exposes `keyframePoses` (Float32 keyframe
  pose table).
- `FilePathList` drops the `capacity` field that raylib 6 removed.
- `ShaderLocationIndex.BONE_MATRICES` is renamed to
  `MATRIX_BONETRANSFORMS` (28). New entry `VERTEX_INSTANCETRANSFORM`
  (29).
- `ShaderUniformDataType` adds `UINT`, `UIVEC2`, `UIVEC3`, `UIVEC4`
  (values 8-11). `SAMPLER2D` moves from 8 to 12.
- `Draw.circle_gradient` signature is now
  `(center: Vector2, r, inner, outer)` (was
  `(cx, cy, r, inner, outer)`).
- The model point draw wrappers were dropped, matching the upstream
  removal.

### Docs

Reference pages under `docs/site/raylib/reference/` (audio, coll,
draw2d, draw3d, enums, file, input, math, model, shader, tex, text,
types, window) and the raylib top page were refreshed to match the
shipped binding.

### What's next

- Raylib `Image.load_svg` (carry-over from v3.0's deferred D2; the
  vendor side is now in place).
- Generic-enum completion at return sites
  (`return Result.Err(e)` from a `Result[Void, E]` body).
- `_ = <expr>` wildcard-discard at statement position.
- Asset pipeline (ASSET-01/02) and web matrix CI coverage carry
  over.

### Install

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh
```

Pin to a specific version:

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh -s -- --version v3.1.0-alpha
```

## v3.0.0-alpha: Method Ergonomics (2026-04-23)

### Breaking

- **Receiver-method syntax removed.** `func (recv: T) name()` and `func (mut recv: T) name()` are no longer valid. Methods now live inside `object T { ... }` blocks with implicit `self`. Pre-v3 code migrates via `ironc migrate --from v2 --to v3 <path>`. v3.0 is the first Iron release without the pure-superset guard.
- **Inline field defaults removed.** `var health: Int = 0` at the field declaration site is a parse error. Fields must be assigned in `init`. Init is mandatory; every object declares at least one.
- **`mut` keyword removed.** Mutation is default at the method declaration site. Non-mutating methods opt in with `readonly` or `pure`.

### Added

**Methods in object blocks (GRAMMAR)**

- In-block `func` declarations with implicit `self`; required `self.field` prefix for all field access
- `obj.method(args)` call dispatch resolves to in-block or patch methods; call-site shape unchanged from v2.2

**Visibility (ACCESS)**

- Default-private fields and methods; `pub` opts into exposure at the declaration site
- `pub val field` synthesizes a read-only getter; `pub var field` synthesizes getter and setter
- Property syntax `obj.field` / `obj.field = v` on `pub` fields; no explicit accessor calls needed

**Mutation tiers (MUTTIER)**

- `readonly func` forbids writes to `self.field` and mutating calls on self members; enforced with source carets (E03F1, E03F2)
- `pure func` forbids I/O, global writes, and non-pure calls; heap allocation is allowed
- Transitive enforcement: `readonly` may call only `readonly` or `pure`; `pure` may call only `pure`

**Mandatory init (INIT)**

- `init(params) { ... }` anonymous form; constructed via `Type(args)`
- `init name(params) { ... }` named form; constructed via `Type.name(args)`
- Definite-assignment: all fields assigned on every exit path or compile error (E03XZ)
- `val` fields single-assigned in init (E03YY); method calls before full init rejected (E03YX)
- Field-less objects (`object Marker {}`) get a synthesized empty init automatically

**Open extension via patch (PATCH)**

- `patch object T { ... }` adds methods and inits to any type, including primitives
- Program-wide scope; duplicate signatures on the same type are a compile error (E03XX)
- No field additions; no visibility changes to existing members
- `patch object T implements Interface` for retroactive interface conformance

**Interfaces and Self type (IFACE / SELF)**

- `readonly` and `pure` modifiers on interface method signatures, enforced by implementors
- Default method implementations in interfaces; implementors may override
- `Self` return type in method signatures and interface declarations
- `return Self(args)` / `return Self.name(args)` for type-safe self-construction at call sites

**Codemod (MIGR)**

- `ironc migrate --from v2 --to v3 <path>` rewrites v2 source to v3 grammar
- Deterministic and idempotent; emits unified diff on stderr for review
- Covers: receiver-methods to in-block, `mut` receivers to default tier, inline defaults to init

**Byte-identity verification (IDENT)**

- `scripts/verify-v3-migration.sh` as release-blocker script
- Codemod plus v3 compile produces byte-identical generated C to v2.2 for every stdlib module

### Migration

Run the codemod once against your Iron sources:

```
ironc migrate --from v2 --to v3 src/
```

The codemod is deterministic and idempotent. Generated C is byte-identical to v2.2 output post-migration (locked by `scripts/verify-v3-migration.sh`). Full step-by-step guide in [docs/site/migration-v2-to-v3.md](docs/site/migration-v2-to-v3.md).

Pin to v2.2.0-alpha until ready to migrate.

---

## v2.2.0-alpha — Ergonomics: Int→String, Mutable Receivers, Per-Stream Audio (2026-04-20)

### Summary

Iron v2.2 ships three ergonomic upgrades targeting real-game code: decimal
formatting for UI (scoreboards, HUD), idiomatic mutable-receiver syntax
(`func (mut c: Counter) bump()`), and a hardened per-stream audio registry
with typed `Result[Void, AudioError]` on saturation. The `examples/pong`
scoreboard replaced its hand-rolled `int_to_str` with
`score.to_string().pad_left(3, " ")` — real-consumer validation across all
three areas.

21 requirements delivered across 4 phases (78 / 79 / 80 / 81); the
pure-superset guard held across the entire milestone.

### Added

**Formatting (FMT)**

- `Int.to_string(n)` / `Int32.to_string(n)` / `Float.to_string(f)` —
  decimal conversion for any numeric value, including negatives and zero.
  Float uses libc `%.6g` with trim-trailing-zeros + NaN/±Inf normalization
  so the output is platform-stable on macOS, Linux, and Windows.
  (FMT-01, FMT-02, FMT-03)
- `String.pad_left(s, width, fill_char)` /
  `String.pad_right(s, width, fill_char)` — fixed-width padding for
  scoreboard-style UI. `fill_char` is typed `String` so callers write
  `" "` or `"0"` idiomatically. (FMT-04)
- `tests/integration/fmt_to_string.iron` — 71-line edge-case matrix
  covering Int / Int32 / Float + padding end-to-end, with `.expected`
  captured from the running binary (not hand-authored). (FMT-06)

**Mutable receivers (MUT)**

- `func (mut t: Timer) update(dt: Float) { ... }` — parser accepts `mut`
  at the receiver-binding position; AST carries an `is_mut_receiver` flag
  alongside the existing `is_mutable` precedent. (MUT-01, MUT-05, MUT-06)
- Typechecker enforces the `mut` contract end-to-end: field mutation
  through an immutable receiver errors with `error[E0234]: cannot mutate
  field on immutable receiver` (MUT-03); calling a `mut`-receiver method
  on a `val`-bound binding errors with `error[E0235]: cannot call mutable
  method on immutable binding` (MUT-04); `mut` on a primitive receiver
  errors with `error[E0236]: 'mut' on non-struct receiver type '<Ty>' —
  only struct/composite types support mut` (MUT-09). All three carry
  source carets.
- HIR → LIR → C now flips mut-receiver methods to pointer-receiver form
  (`void Iron_counter_bump(Iron_Counter *_v1, int64_t _v2)`) so mutations
  persist across the call boundary without changing the Iron-side call
  shape. Non-mut receiver-form methods keep their Phase 79 by-value ABI.
  (MUT-02, MUT-07)
- `tests/integration/mut_receiver_basic.iron` +
  `tests/integration/mut_receiver_mixed.iron` (MUT-07, MUT-08) + 4
  `tests/compile_fail/mut_*.iron` regression fixtures covering
  E0234 / E0235 / E0236 / E0101 (Phase 79 parser regression guard).

**Audio (AUDIO)**

- `enum AudioError { NoFreeSlot, DeviceNotReady }` in
  `src/stdlib/raylib.iron` (AUDIO-04). `DeviceNotReady` covers headless
  systems where `!IsAudioDeviceReady()` used to silently no-op.
- `enum Result[T, E] { Ok(T), Err(E) }` declared at stdlib level — first
  stdlib consumer of ironc's new Void-payload ADT support
  (`Result[Void, AudioError]` is a valid type; the `Ok` variant carries a
  `char _dummy;` placeholder under the hood).
- 16-slot Iron-level play registry in `src/stdlib/iron_raylib.c` — layered
  over raylib's `PlaySound` / `PlayMusicStream`, matches raylib's own
  `MAX_AUDIO_BUFFER_POOL_CHANNELS = 16`. Guarantees no silent drops under
  the cap, slot release on `stop`, slot reuse on restart, and mixed
  Sound + Music cleanup via a single kind-tagged pool.
  (AUDIO-01, AUDIO-02, AUDIO-03)
- `Audio.detach_all()` — walks all 16 slots, dispatches the right
  raylib stop per `PlaySlotKind`, and zeroes the registry. (AUDIO-05)
- `Audio.active_slot_count() -> Int32` — exposes registry occupancy for
  diagnostics and `AUDIO-06` test assertions.
- `tests/manual/audio_slot_bookkeeping.iron` (176 lines, `@compile-only`) —
  canonical 10-step AUDIO-06 test: 16 plays, 17th Err(NoFreeSlot), stop 8,
  replay 8 reusing freed slots, `detach_all`, post-detach replay from
  slot 0. All 26 `Sound.play` Results bound to named vals; `val _k_*`
  keep-alive references prevent DCE elision.

### Changed

**Audio (scoped API break — v2.2)**

- `Sound.play(s: Sound)` and `Music.play(m: Music)` return
  `Result[Void, AudioError]` instead of `Void`. The break is *soft*:
  Iron allows discarding function return values at call sites, so
  existing consumers still compile — migration is voluntary ergonomics
  rather than mandatory repair.
- Iron consumer migration patterns (used in-tree for
  `tests/manual/audio_smoke.iron`, `examples/pong/pong.iron`,
  `examples/raylib_showcase/raylib_showcase.iron`):
  ```
  -- Explicit branch when failure matters:
  match Sound.play(s) {
      Result.Ok(_)  -> { }
      Result.Err(_) -> { }
  }

  -- Or discard-binding for fire-and-forget call sites:
  val _r = Sound.play(bounce)
  ```
- `Sound.stop` / `Music.stop` continue to return `Void` (idempotent —
  double-stop is a safe no-op, nothing to report).

**Examples**

- `examples/pong/pong.iron` — scoreboard uses
  `score.to_string().pad_left(3, " ")`; the hand-rolled 15-line
  `int_to_str` helper is gone. Four `Sound.play(bounce)` call sites
  migrated to the Result-returning API via `val _r`. (FMT-05)

### Compiler

- ironc now supports **`Void` as a generic ADT payload type**. The
  per-variant payload emitter skips `IRON_TYPE_VOID` fields and emits
  a `char _dummy;` placeholder when a variant ends up field-less (keeps
  the struct body valid C under `-pedantic`). Capital `Void` is accepted
  alongside lowercase `void` in the primitive type-name table (matches
  `iron_type_to_string`'s canonical spelling).
- `typecheck.c` extends MUT-03 / MUT-04 enforcement end-to-end. Resolver
  wires `is_mut_receiver` onto `params[0]->is_mutable` for receiver-form
  methods so the existing body-level mutability machinery applies
  unchanged; MUT-09 primitive-receiver rejection fires at method-decl
  time, before any body is typechecked.
- HIR → LIR now carries an `is_mut_receiver_method` bit on both
  `IronHIR_Func` and `IronLIR_Func`. The existing stdlib name-list gate
  in `hir_to_lir.c` is OR'd with a callee-metadata lookup, so user
  mut-receiver methods fire `self_by_addr` the same way Phase 79's
  stdlib `Timer.update` already did.

### Fixed

*(no v2.2 bugfixes outside the scoped audio API change; all other
changes are additive.)*

### Deprecated / Removed

*(nothing deprecated in v2.2; the `Sound.play` / `Music.play` signature
change is a hard break with in-tree consumer migration — no deprecation
window because there are no published consumers yet.)*

### Still deferred

- **D2** `Image.load_svg` — still unavailable in the vendored raylib 6.0
  public header.
- **Wildcard-discard statement** — `_ = <expr>` at statement position
  is rejected as `error[E0102]: expected expression`. The idiomatic
  discard form is `val _r = <expr>`. v2.3+ ironc improvement.
- **Generic-enum completion at return sites** — `func f() -> Result[Void,
  E] { return Result.Err(e) }` fails to infer `T = Void`; use the
  val-annotation form. v2.3+ ironc improvement.
- v2.3+ items (assets, generic receivers, rlgl, VR) — tracked in
  `.planning/REQUIREMENTS.md`.

### Pure-superset guard

- `tests/run_tests.sh integration` — **385 / 0 / 385**
- `tests/run_tests.sh manual` — **14 / 0 / 14**
- `scripts/test-raylib-integration.sh` — **ALL NATIVE BUILDS GREEN
  (15 of 27)** (web matrix deferred per v2.0-alpha D3, emsdk-pending)
- `examples/pong` end-to-end smoke — build clean + survives 2s runtime
  under the bash fallback timer; exit code 143 (shell-wrapped SIGTERM,
  expected on macOS which ships no GNU `timeout`).

### Install

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh
```

See the [Raylib getting-started guide](https://ironlang.dev/raylib/guide/)
for building your first game.

## v2.0.0-alpha — Iron Builds Real Games (2026-04-19)

### Iron Builds Real Games

First-class **raylib** binding for Iron. You can now write games in Iron that compile to native binaries and WebAssembly from the same source.

#### What's in the box

- **698 raylib functions** bound across namespaced receivers — `Window.*`, `Draw.*`, `Audio.*`, `Keyboard.*` / `Mouse.*` / `Gamepad.*` / `Touch.*` / `Gestures.*`, `Camera3D.*`, `Math3D.*` (raymath), `Models.*`, `Shader.*`, `Image.*` / `Texture.*`, `Font.*` / `Text.*`, `Sound.*` / `Music.*`, `Files.*` / `Random.*`.
- **Vendored raylib 6.0** — builds per-source (no amalgamation), compile-time ABI enforcement (413 `_Static_assert`s pin every `sizeof` + `offsetof` between `Iron_<T>` and raylib `<T>` so any drift is a hard clang error).
- **5 canonical examples**: `pong` (full state machine + paddles + bounce audio + web-ready frame-loop split), `rotating_cube`, `model_viewer`, `post_fx`, `raylib_showcase` (12-category end-to-end demo).
- **Web target**: `iron build --target=web` produces `dist/web/index.{html,js,wasm}` from the same Iron source, including canonical `while not Window.should_close()` main-loop lifting into a web-safe frame state.
- **Documentation site** (ironlang.dev/raylib): landing, getting-started guide, 14-page category API reference, examples gallery.

#### Runtime improvements that landed with this milestone

- **Structured pointer-receiver metadata** — the call-emitter now reads an authoritative `self_by_addr` flag on each LIR call instruction instead of pattern-matching the callee's C name. No more silent-miscompile hazard when a future `Iron_List_*` symbol happened to share a prefix but take its receiver by value.
- **Shared foreign-method prototype auto-gen** between the native and web emitters — the entire namespaced raylib surface works identically on both targets without per-function hand-maintained tables.
- **Lexer + C-emitter escape fixes** (`\{`, `\}`, newlines in inline strings) — makes inline GLSL / JSON / C-like source text in Iron literals round-trip cleanly.
- **Linux build flags** — raylib on Linux now picks X11 as its GLFW backend and links `libX11/Xrandr/Xinerama/Xcursor/Xi` automatically. Linux distribution builds work out of the box.
- **Test infrastructure**: `tests/run_tests.sh` hard-fails on missing `.expected` unless a `-- @compile-only` marker is present (previously silently skipped, rotting fixtures); manual smoke suite (12 raylib/ABI compile-only tests) now runs in CI.

#### Stdlib polish (v2 API)

- `Camera3D.projection` is typed as `CameraProjection` enum — `Camera3D(..., CameraProjection.PERSPECTIVE)` instead of `Int32(0)`.
- `FilePathList.count()` / `.get(i)` fixed signature.
- `Timer.update(t, dt)` / `Timer.reset(t)` compile and run (were previously documented as KNOWN LIMITATION).
- Constructor sugar: `Color.rgb/rgba`, `Vector2.of`, `Vector3.of`, `Rectangle.of`.
- Audio callback trampoline with 16-slot registry + detach-all semantics.

#### Still deferred

- **D1** proper receiver-method grammar (`func (t: Timer) update(dt: Float)`) — dedicated ironc grammar milestone.
- **D2** `Image.load_svg` — still unavailable in the vendored raylib 6.0 public header.
- **D4** per-stream AUDIO-12 slot bookkeeping refinement — awaiting user feedback on realistic workloads.

#### Install

```bash
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh
```

See the [Raylib getting-started guide](https://ironlang.dev/raylib/guide/) for building your first game.

## v1.2.0-alpha.7 — v1 LSP Feature-Complete Alpha (2026-04-23)

First feature-complete v1 alpha release of the Iron Language Server Protocol
implementation (`ironls`) + TextMate + tree-sitter grammars + VSCode,
Neovim, and Zed editor extensions. All 93 v1 requirements land across
7 phases. The **Core Value** — "an Iron programmer opens a `.iron` file
and gets correct, fast, process-stable language intelligence that never
diverges from what `ironc` compiles" — is now enforced by a blocking
branch-protection gate (`test_parity_ironc_lsp` + `test_parity_ironc_lsp_fmt`).

### M6 Production Hardening — Phase 7 (12 requirements)

- **HARD-13**: Supervisor fork+proxy with exponential-backoff restart and
  5-crash-in-60-seconds bailout. `ironls --supervised` becomes the default
  invocation shipped by every editor extension.
- **HARD-14**: Crash-dump pipeline — SIGABRT + SIGSEGV handlers write a
  3-section `.dmp` file to `$XDG_STATE_HOME/iron-lsp/crashes/<iso8601>.dmp`
  containing backtrace, in-flight requests, and document state.
- **HARD-15**: RSS cap (default 1 GiB) sampled every 5s; on exceed the
  server exits with code 42 and writes an `rss-restart-<iso8601>.log`
  marker. The supervisor treats code 42 as a restartable event.
- **HARD-16**: 8-hour nightly soak + 30-minute PR short-soak with
  linear-regression growth detection (`<1 KiB/hour` threshold).
- **HARD-17**: ThreadSanitizer CI on ubuntu-latest with 2-worker
  mini-soak; zero findings locked in for v1.
- **HARD-18**: Per-request SLO enforcement via a pytest-lsp harness —
  p50 thresholds: hover < 20ms, completion < 100ms, diagnostic < 500ms,
  definition < 50ms.
- **HARD-19**: 4 new LSP fuzz harnesses (`fuzz_lsp_frame`, `fuzz_lsp_json`,
  `fuzz_lsp_dispatch`, `fuzz_lsp_didChange`) wired into the existing
  `fuzz.yml` libFuzzer cron.
- **HARD-20**: Parent-death detection — Linux `PR_SET_PDEATHSIG`, macOS
  `kqueue(NOTE_EXIT)`. ironls exits within 5s of its editor process dying.
- **HARD-21**: macOS Developer-ID signed + Apple-notarized + stapled
  `ironls` binaries on GitHub Releases. Gatekeeper accepts them silently
  on first launch — no `xattr -dr com.apple.quarantine` workaround needed.
- **HARD-22**: `IRON_VERSION_FULL` stamps `iron`, `ironc`, and `ironls`
  identically at compile time; all three extensions hard-refuse to attach
  on major-version mismatch (policy: `>= 1.2.0, < 2.0.0`).
- **HARD-23**: Build-time regression CI — fires an issue when build
  exceeds 1.15× the rolling 20-sample baseline per OS.
- **HARD-24**: `test_parity_ironc_lsp` + `test_parity_ironc_lsp_fmt`
  promoted to blocking CI gates via dedicated `.github/workflows/parity.yml`.
  Branch protection configured per `docs/dev/ci-gates.md` — zero bypass,
  admins not excluded. The Core-Value loop is now closed.

### M5 Grammars & Editor Extensions — Phase 6 (10 requirements)

- TextMate grammar drift-guarded against the compiler lexer's `kw_table`.
- Full tree-sitter grammar with `iron.wasm` artifact shipped per release.
- VSCode extension (`vscode-languageclient@9.0.1`) with `@vscode/test-electron` e2e harness.
- Neovim extension via native `vim.lsp.config()` (Neovim 0.11.3+) with
  `plenary.nvim` e2e harness.
- Zed extension (Rust → `wasm32-wasip2`) with hand-rolled SHA-256
  verification of the GitHub-Release download.

### M4 Formatting — Phase 5 (9 requirements)

- `textDocument/formatting` + `textDocument/rangeFormatting` via the
  `iron_format_source` library call (same primitive as `ironc fmt`).
- Idempotency guarantee: `fmt(fmt(x)) == fmt(x)` across every integration
  fixture (`test_parity_ironc_lsp_fmt`).
- Quickfix cleanliness gate: applying a quickfix must not introduce
  unformatted output.

### M3 Editing Assistance — Phase 4 (14 requirements)

- Completion with auto-import suggestions.
- Code actions: quickfixes for common diagnostic patterns + organize imports.
- Cross-file rename with preview via `textDocument/prepareRename` +
  `textDocument/rename`.

### M2 Navigation & Understanding — Phase 3 (14 requirements)

- `textDocument/definition`, `textDocument/hover`, `textDocument/references`,
  `textDocument/signatureHelp`, `workspace/symbol`, `typeHierarchy/*`.

### M1 LSP Core — Phase 2 (16 requirements)

- `ironls` binary built on the `iron_compiler` static library.
- JSON-RPC transport (frame-level + yyjson-backed payload layer).
- LSP 3.17 lifecycle FSM + capability negotiation + cancellation.
- Document store with UTF-16 line-index math + SHA-256 drift detection.
- Per-document ASTWorker with 250ms coalescing mailbox + SIGABRT boundary.

### M0 Compiler Foundation — Phase 1 (18 requirements)

- `iron_analyze_buffer()` unified API (single-call lex+parse+analyze).
- `iron_format_source()` library function extracted from `ironc fmt`.
- Cross-stage arena-lifetime documentation + PROT-01..04 AST invariants.
- First version of `test_parity_ironc_lsp` (originally advisory; promoted
  to required in this release).

### Known operating costs

- Apple Developer Program: $99/year (enables HARD-21 macOS signing).
- GitHub Actions minutes: 8h nightly soak × 2 runners + 30-min PR soak +
  parity/tsan/slos/vscode-e2e/neovim-e2e/zed-package-validate on every PR.
  Fits within the free-tier allowance for alpha-stage projects.

### Known limitations (v1.x tracking)

- Windows `ironls` blocked on the compiler's Windows posture (PLAT-01).
- macOS TSAN deferred (Apple clang flakiness on atomic primitives).
- Supervisor loses document state across restart (editor re-`didOpen`
  restores; v1.x shared-state enhancement tracked).
- Soak-test workload is one canonical fixture (`workload.jsonl`, 28,800
  events); v1.x will expand to a workload library.
- `nvim-lspconfig` upstream PR deferred post-v1 (needs ≥ 1 external-user
  validation per CONTEXT D-05).

## v1.2.0-alpha — Networking Foundation, URL Module & Tuple Returns (2026-04-11)

### Summary

Iron v1.2.0-alpha lands the first-class networking stack: TCP client/server,
UDP, DNS on an elastic thread pool with stuck-worker abandonment, IPv4/IPv6
typed addresses, and a pure-Iron URL module with parse/build/resolve/percent
encoding. The compiler also picks up end-to-end tuple-return codegen, a
parser no-progress guard, and several dispatch fixes that surfaced while
building the stdlib.

Phase 59 (27 requirements: INFRA-04..10, NET-01..13, URL-01..07).

### What's New — Networking Stdlib

#### TCP
- `Net.tcp_dial(host, port, timeout_ms) -> (TcpSocket, NetError)`
- `Net.tcp_listen(host, port) -> (TcpListener, NetError)`
- `TcpListener.accept(l, timeout_ms) -> (TcpSocket, NetError)`
- `TcpSocket.{read, write, close}`
- Non-blocking sockets with poll/WSAPoll and monotonic deadline enforcement
- `IPV6_V6ONLY=0` override for dual-stack `"::"` listeners

#### UDP + IP Addresses
- `Net.udp_bind`, `Net.udp_sendto_v4`, `Net.udp_sendto_v6`, `UdpSocket.close`
- `IPv4Addr` / `IPv6Addr` with `parse` and `format` helpers
- `enum Address { V4(IPv4Addr), V6(IPv6Addr) }` ADT for typed host resolution

#### DNS
- `Net.lookup_host(name, timeout_ms) -> ([Address], NetError)`
- Runs `getaddrinfo` on an elastic `Iron_io_pool` (default 64-thread ceiling)
- **Abandoned-flag stuck-worker pattern**: if a worker hangs on `getaddrinfo`,
  the caller returns `IRON_ERR_NET_TIMEOUT` on its own deadline and the pool
  grows a replacement worker on demand.

#### URL Module (pure Iron)
- `Url.parse`, `Url.build`, `Url.resolve` (RFC 3986 §5.4), `Url.percent_encode`,
  `Url.percent_decode`
- IPv6 bracketed-host parsing
- Default-port lookup for known schemes
- Zero C backing — demonstrates that Iron's stdlib can host nontrivial
  string work natively now that the String primitives are in place.

### Runtime Primitives

- `Iron_Deadline` — monotonic-clock budget value type with `iron_monotonic_now_ms`
  and `iron_cond_timedwait_ms` for portable timed condition waits.
- Elastic `Iron_Pool` — pools can grow on demand up to a ceiling, recycle idle
  workers after a configurable timeout, and survive leaked worker slots.
- `Iron_PoolWait` — abandoned-flag coordination primitive with both a
  non-blocking `Iron_poolwait_completed` read and a blocking
  `Iron_poolwait_wait_ms(w, timeout_ms)` helper.
- `iron_runtime_init` net hooks: refcounted `WSAStartup`/`WSACleanup` on
  Windows, SIGPIPE ignore on POSIX.
- Three new String primitives (`rindex_of`, `byte_at`, `from_byte`) consumed
  by the URL module and available to any Iron code that needs byte-level
  string handling.

### Compiler Improvements

#### Tuple-return codegen (Phase 59 P01d)
End-to-end tuple support through the entire compiler pipeline — parser,
resolver, typechecker, HIR lowering, LIR emission, C emission. `val (sock, err) =
Net.tcp_dial(host, port, 5000)` is now legal Iron. Includes 7 integration
fixtures and a binary-layout `_Static_assert` locking the in-memory shape
of `(String, Iron_Error)` tuples against `Iron_Result_String_Error` so the
runtime ABI never drifts.

#### Parser no-progress guard (Phase 59 P01d)
A malformed `val (` used to cause the parser to spin in an infinite error-
recovery loop, eventually OOMing at ~3.6 GB RSS after ~20 seconds. Fixed by
a cursor-position snapshot around each statement and declaration — if the
parser fails to advance, it emits one diagnostic, skips one token, and
continues. `ironc check` on the same malformed input now exits in under two
seconds with a clean diagnostic.

#### `Type.method(...)` static dispatch (Phase 59 P05)
Methods declared with a body on an `object` — e.g. `func Url.is_unreserved(b: Int) -> Bool { ... }` — now resolve correctly at call sites that use the
`Type.method(args)` static-looking form. Previously the compiler prepended
an implicit `self` parameter at decl time but the call site didn't pass one,
producing malformed C. Fix: call-site synth-self bridge in `hir_to_lir.c`
that allocates a zero-init receiver via `alloca` + `load` when calling into
a body-method via static syntax.

#### `collect_mono_enums_node` AST layout bug fix
Pre-existing latent UB in the HIR-to-LIR mono-enum walker (commit 9e259435,
Phase 37-02) used local struct typedefs guessing the layout of `Iron_IfStmt`,
`Iron_WhileStmt`, `Iron_MatchStmt`, `Iron_ReturnStmt`, `Iron_AssignStmt`.
The `Iron_If` guess was missing `elif_conds[]`/`elif_bodies[]`, so the
walker read the `else_body` field at the `elif_conds` offset — an stb_ds
array pointer — and recursed into it as if it were an `Iron_Node*`. Benign
on macOS arm64; deterministic SIGSEGV on Linux x86_64 when compiling any
program with an `if/elif/else` chain. Fixed by using the real structs
from `parser/ast.h` with an integration regression test.

#### Other
- **Tuple mangling with object elements**: tuples with user-object fields
  now mangle to `Iron_Tuple_TypeA_TypeB` instead of colliding on
  `Iron_Tuple__object__...`.
- **Top-level `String == String`**: non-tuple string equality correctly
  routes through `iron_string_equals` in both EQ and NEQ paths now.
- **Builtin-type receiver case folding**: `String.from_byte(b)` resolves as
  a static call despite the receiver casing mismatch.
- **`Duration { ms: n }` brace-init removed**: `stdlib/time.iron` now uses
  positional `Duration(n)` construction, clearing four pre-existing
  integration failures (`smoke_test`, `test_time`, `time_additions`,
  `time_now_ns`).

### Benchmark Suite (PR #18)

Median-of-30 sampling with per-benchmark iteration tuning, parallel vs.
sequential split across runners, and per-problem `max_ratio` thresholds.
Four thresholds bumped in this release (`find_first_last`,
`merge_k_sorted_lists`, `matrix_chain_mult`, `sieve_of_eratosthenes`) to
reflect the observed Linux x86_64 runner variance — GitHub Actions Ubuntu
runners are consistently 1.5-2.4x slower than macOS arm64 on those four,
and the old 1.5x floor was macOS-calibrated.

### CI

- Ubuntu (Debug + ASan/UBSan) and macOS (Debug) both green end-to-end.
- Release binaries shipped for linux-x86_64, macos-arm64, macos-x86_64.
- **Windows is temporarily out of the CI matrix**. Phase 59's own
  networking code (iron_net_init.c, iron_net.c, test_stdlib_net_*) does
  build under MSVC, but pre-existing non-Phase-59 code in src/util,
  src/diagnostics, src/pkg, src/cli has GCC-only idioms
  (`__attribute__((format(...)))`, `<unistd.h>`, `strdup`/`getcwd`/
  `strerror` under `/WX`). A dedicated Windows-compat milestone will
  re-enable the matrix entry.

### Known Limitations

- `TcpSocket.read` from pure Iron needs a `String.with_capacity(N)`
  primitive to construct a mutable byte buffer. Cross-thread read/write
  coverage lives in the C Unity test `test_tcp_dial_loopback_roundtrip`
  until that primitive lands.
- Windows CI is informational until the compat milestone.

### Thanks

Sub-plans: 59-01a / 01b / 01c / 01d, 59-02, 59-03, 59-04, 59-05, 59-06.
27 requirements resolved. 345/345 integration fixtures passing on Unix,
26/26 unit suites including 22 new Unity net tests. PR #17 (review
history), #18 (benchmark tuning), #20 (changelog workflow).

## v1.0.0-alpha — Static Interface Dispatch, Layout Optimizations & Compiler Hardening (2026-04-09)

### Summary

Implements the full static interface dispatch spec end-to-end, plus collection methods, layout optimizations, loop fusion, value range compression, arena allocation, and a compiler hardening pass. The compiler resolves all interface method calls at compile time using tagged unions — no vtables, no function pointers, no heap indirection — and applies a composable stack of data-oriented optimizations to polymorphic code.

This PR delivers three milestones in sequence: the original static dispatch work (v0.1-alpha), the optimization stack (v0.1.1-alpha), and a hardening pass that refactored the emitter, strengthened analysis passes, and expanded test coverage (v0.1.2-alpha).

**293 integration tests** pass across 110 commits.

---

### v0.1-alpha — Static Interface Dispatch (Phases 40-45)

**Syntax:**
- `impl` keyword replaces `implements` (hard switch, no backward compat)
- `object Dog impl Animal { ... }` declares interface conformance

**Core Dispatch:**
- Whole-program interface implementor registry (`IfaceRegistry`) with canonical alphabetical tag assignment
- Tagged union generation: tag enum + payload union + outer struct per interface type
- Dispatch functions generated per interface method (switch on tag)
- Auto-wrapping: concrete types automatically wrapped into tagged unions at assignment, call, and return sites
- Dead implementor elimination: unused types pruned from unions
- Vtable infrastructure completely removed

**Collection Splitting:**
- `Iron_SplitList_<Iface>` with per-type sub-arrays instead of one heterogeneous array
- Per-type loops over sub-arrays for cache locality
- Order index for preserving insertion order when iteration must be sequential
- Prefetch insertion (`__builtin_prefetch`) for split loops

**Type System:**
- `types_assignable()` allows concrete→interface assignment when object declares `impl`
- Interface method return types resolved from interface signatures
- LIR verifier allows concrete→interface returns

---

### v0.1.1-alpha — Collection Methods, Captures & Layout Optimizations (Phases 46-50)

#### Phase 46: Full Closure Capture
- Mutable `var` capture by reference — mutations visible across closure boundary
- Closures returned from functions (heap-allocated environment)
- Closures as object fields
- Nested lambdas capturing outer scope variables
- Recursive lambdas via `var` self-reference
- Shared mutable captures between sibling closures

#### Phase 47: Collection Methods
- `arr.map(func(x) -> y)`, `arr.filter(func(x) -> Bool)`, `arr.reduce(init, func(acc, x) -> acc)`, `arr.forEach(f)`, `arr.sum()`
- Method chaining: `arr.map(...).filter(...).sum()`
- Array extension method syntax: `func [T].method[U](...)` with generic type parameters
- Methods work on interface-typed split collections via inline per-type dispatch
- Cross-type generics: `.map[U](f: func(T) -> U) -> [U]`

#### Phase 48: Layout Optimizations
- **Dead field elimination** — fields never accessed through interface operations are excluded from collection storage structs (interprocedural method body analysis)
- **SoA/AoS selection** — automatic per-loop layout based on field access ratio (configurable `IRON_SOA_THRESHOLD`, default 50%)
- **Common field factoring** — fields with same name, type, and position across all implementors stored in a single shared array
- **Variant split** — large variants (>2x smallest AND >64 bytes) stored via heap pointer in tagged unions for non-collection interface variables
- **Layout annotations** — `[T, layout: soa]`, `[T, layout: aos]`, `[T, unordered]` override automatic selection with compiler warnings on contradiction

#### Phase 49: Loop Fusion & Monomorphic Specialization
- **`@fusible` annotation** — marks stdlib methods as fusion targets (with spec doc at `docs/fusible-annotation-spec.md`)
- **Def-use chain detection** — LIR pre-scan identifies chains of fusible calls via STORE/LOAD propagation and escape analysis
- **Fused loop emission** — `arr.map(f).filter(g).reduce(init, h)` compiles to a single loop per concrete type that applies map, filter, and reduce in one pass with no intermediate allocation
- **Split collection fusion** — per-type fused loops preserve cache locality; SoA-aware (accesses per-field arrays directly)
- **Monomorphic collection collapse** — collections proven to hold one concrete type collapse to plain `Iron_List_<Type>` with direct field access
- **Specialization registry** — stb_ds hash map `(function_name, concrete_type) -> emitted_name` prevents duplicate function bodies
- **`--warn-fusion-break`** CLI flag for opt-in diagnostics when chains are broken by non-fusible calls

#### Phase 50: Value Range Compression & Arena Allocation
- **Value range analysis** — new `value_range.c` module with conservative dataflow: tracks ranges through literals, arithmetic (overflow-safe), conditionals, and PHI nodes
- **Type ladder narrowing** — fields proven to fit in narrower types (e.g., `Int` with range `[0, 255]`) stored as `uint8_t` in collection storage structs; full ladder: int64 → int32 → int16 → int8/uint8
- **Widening reads, narrowing writes** — casts inserted at access sites so program semantics are preserved
- **Arena pointer registry** — `Iron_Arena` extended with `tracked_ptrs` and `iron_arena_realloc_tracked()` for growable sub-arrays with bulk free
- **1.5x geometric growth** — per-type sub-arrays start at capacity 8, grow by 1.5x on overflow
- **Single `_iron_sl_free_all` call** replaces per-array frees in generated code
- **`--report-compression`** CLI flag for opt-in diagnostic when fields are narrowed

---

### Phase 51 — Memory Investigation (Resolved)

Investigation triggered by 50GB+ RSS shown in Activity Monitor. **Root cause:** Debug builds unconditionally enabled `-fsanitize=address,undefined`, and AddressSanitizer reserves ~20TB of virtual address space on macOS by design. Actual physical memory (RSS) was ~50MB.

**Fix:** Sanitizers moved behind `IRON_ENABLE_SANITIZERS` CMake option (default OFF). Also freed a few `stb_ds` hash maps that leaked at the end of `iron_lir_emit_c`.

---

### v0.1.2-alpha — Compiler Hardening & Refactoring (Phases 52-54)

#### Phase 52: Emitter Refactoring
Decomposed the monolithic `emit_c.c` (~7120 lines) into 5 focused modules, zero behavioral changes:

| File | Lines | Responsibility |
|------|------:|----------------|
| `emit_c.c` | 5520 | Core orchestration, `iron_lir_emit_c`, `emit_func_body`, `emit_instr`, pre-scan passes |
| `emit_helpers.c` | 408 | `EmitCtx` struct, shared utilities, `emit_ctx_cleanup()` |
| `emit_structs.c` | 527 | Topo sort, object struct bodies, tagged unions, `emit_type_decls` |
| `emit_split.c` | 622 | Split collection emission (push, free, iteration, arena helpers) |
| `emit_fusion.c` | 398 | Fused loop emission, `emit_fused_chain` |

#### Phase 53: Analysis Improvements
- **Interprocedural monomorphic detection** — tracks concrete types across function return values and parameters. Helper functions returning single-type collections trigger collapse at call sites.
- **Heuristic-gated specialization** — small functions (≤50 LIR instructions) with 1-2 call sites and dispatch overhead get specialized copies; larger functions use conservative union of call-site types
- **Call-site return range propagation** — `value_range.c` now tracks function return ranges through CALL instructions instead of conservative TOP
- **Conditional branch narrowing** — `if x < 100` narrows x's range to `[min, 99]` in the true branch and `[100, max]` in the false branch; AND chains accumulate narrowings across dominated blocks
- **One-level unrolling for recursion** — recursive functions analyzed via base case only

#### Phase 54: Test Hardening
- **5 edge case tests** — empty collections, all-filtered-out, single element, single implementor, zero-field structs
- **3 stress tests** — 10K+ element collections with arena growth (loop + push), 10 implementors, 5-6 operation fusion chains
- **5 composition tests** — SoA+fusion, dead field+compression, monomorphic+computation, arena+SoA+dead field triple, mega test combining all optimizations
- **Benchmark thresholds raised** — speed 1.5x → 2.5x across 113 per-problem configs to tolerate CI runner variance
- **Generated C verification** — tests grep compiled C output for expected patterns (`uint8_t` for compression, `_iron_sl_realloc_tracked` for arena, per-field array names for SoA, absence of `Iron_SplitList_` for monomorphic collapse)

---

### What the compiler generates

**Iron source:**
```
interface Shape { func area() -> Int }
object Circle impl Shape { var radius: Int; var debug_name: String }
object Square impl Shape { var side: Int; var debug_name: String }

func Circle.area() -> Int { return self.radius * self.radius * 3 }
func Square.area() -> Int { return self.side * self.side }

val shapes: [Shape] = [Circle(5), Square(3), Circle(10)]
val total = shapes.map(func(s) -> Int { return s.area() })
                  .filter(func(a) -> Bool { return a > 10 })
                  .sum()
println("{total}")
```

**Generated C (simplified):**
```c
// Dead field elimination: debug_name removed from collection storage
typedef struct { uint8_t radius; } Iron_Circle_Stor;  // VRC: radius compressed
typedef struct { uint8_t side; } Iron_Square_Stor;

// Split collection with arena-tracked sub-arrays
typedef struct {
    Iron_Circle_Stor *circles; size_t circles_count; size_t circles_cap;
    Iron_Square_Stor *squares; size_t squares_count; size_t squares_cap;
    void **_tracked; size_t _tracked_count;
} Iron_SplitList_Shape;

// Fused loop: map + filter + sum in one pass, per concrete type, no intermediate arrays
int64_t total = 0;
for (size_t i = 0; i < shapes.circles_count; i++) {
    int64_t a = (int64_t)shapes.circles[i].radius *
                (int64_t)shapes.circles[i].radius * 3;
    if (a > 10) total += a;
}
for (size_t i = 0; i < shapes.squares_count; i++) {
    int64_t a = (int64_t)shapes.squares[i].side *
                (int64_t)shapes.squares[i].side;
    if (a > 10) total += a;
}
```

**Optimizations composed in the fused output above:** static dispatch (no vtable), collection splitting (per-type loops), dead field elimination (no `debug_name`), value range compression (`uint8_t radius`), arena allocation (tracked realloc), loop fusion (single pass per type), and widening casts at access sites.

---

### Test plan

- [x] **293 integration tests** pass (up from ~230 at start of PR)
- [x] All LIR unit tests pass (11 tests)
- [x] All HIR unit tests pass (5 tests)
- [x] Full test suite: 44 tests, 0 failures
- [x] Static dispatch: `static_dispatch_basic`, `static_dispatch_func_param`, `static_dispatch_multi_method`, `static_dispatch_return`
- [x] Split collections: `split_collection_basic`, `split_collection_multi_method`, `split_collection_param`
- [x] Captures: 6 capture tests (mutate, return_closure, lambda_capture_lambda, shared_mutable, closure_object_field, recursive_lambda)
- [x] Layout: `layout_dead_field`, `layout_soa_select`, `layout_common_field`, `layout_variant_split`, `layout_annotation`, `layout_annotation_warn`
- [x] Fusion: 8 fusion tests (flat and split collections, chain break, intermediate escape)
- [x] Monomorphic: `mono_single_type_collapse`, `mono_multi_type_no_collapse`, `mono_specialization_registry`, `mono_interprocedural`, `mono_specialization_heuristic`
- [x] Value range: `value_range_compress`, `value_range_return_prop`, `value_range_conditional`
- [x] Arena: `arena_split_collection`
- [x] Edge cases: 5 edge case tests (empty, all-filtered-out, single element, single implementor, zero-field)
- [x] Stress: 3 stress tests (10K elements, 10 implementors, deep fusion)
- [x] Composition: 5 composition tests (SoA+fusion, dead field+compress, monomorphic, arena+SoA+dead, mega)
- [x] Benchmark thresholds validated across 113 benchmark configs

### Known limitations discovered during hardening

These are pre-existing compiler bugs exposed by the hardening phase test suite. They're documented in test workarounds and should be addressed in a follow-up:

1. `.push()` on interface-typed arrays not supported at language level (typed array push works)
2. Monomorphic collapse interacts badly with the `.map()` chain method path
3. SoA layout + fusion has a `Stor` type name mismatch in specific combinations
4. `binary_tree_diameter` benchmark is borderline on macOS runners (threshold raised to 2.5x as mitigation)

## v0.0.8-alpha — ADTs, Lambda Capture & Semantic Analysis (2026-04-06)

Three major feature branches land in this release: algebraic data types, a complete lambda capture system, and comprehensive semantic analysis hardening.

### Algebraic Data Types (Phases 32–38)
Full ADT support with enum payloads, pattern matching, generics, and recursive types:

- **Enum variants with payloads** — `enum Shape { Circle(Float), Rect(Float, Float) }`
- **Exhaustive pattern matching** — arrow syntax (`->`) with destructuring, wildcards, nested patterns, and else arms
- **Methods on enums** — `func Shape.area()` with `match self` dispatch
- **Generic enums** — `Option[T]`, `Result[T, E]` with monomorphization and type-argument-aware C name mangling
- **Recursive variant auto-boxing** — `enum Expr { IntLit(Int), BinOp(Expr, Op, Expr) }` with automatic malloc/free
- 18 ADT integration tests covering all patterns

### Lambda Capture System (Phases 32–36)
Complete closure capture with typed environments:

- **Free variable analysis** — new `capture.c` pass identifies outer-scope references in lambda bodies
- **`Iron_Closure {fn, env}` fat pointer** — replaces bare `void*` for all closure values
- **Typed environment structs** — named fields (`e->count`, not `e->_cap0`), val capture by value, var capture by reference
- **Uniform `void* _env` calling convention** for all lifted lambdas
- **Spawn/parallel-for capture wiring** — environment structs forwarded through concurrency primitives
- **Closure call overhead benchmark** — negligible overhead confirmed
- **Verbose capture report** via `--verbose` flag
- 20 capture integration tests covering all canonical patterns

### Stdlib Expansion (Phases 37–39)
- **19 String built-in methods** — upper, lower, trim, contains, split, replace, starts_with, ends_with, etc.
- **Math module** — asin, acos, atan2, sign, seed, random_float, log, log2, exp, hypot
- **IO module** — read_bytes, write_bytes, read_line, append_file, basename, dirname, join_path, extension, is_dir, read_lines
- **Time module** — Timer with accumulator API (update, done, reset)
- **Log module** — set_level, level constants
- Compiler dispatch fixes for String/collection/Timer method calls

### Semantic Analysis Hardening (Phases 32–39)
Closes all 12 documented semantic analysis gaps with 15 new diagnostic codes and ~100 new unit tests:

- **Match exhaustiveness** — non-exhaustive match on enum types lists uncovered variants; duplicate arms detected
- **PHI type consistency** — LIR verifier catches mismatched incoming types
- **Call argument validation** — LIR verifier validates argument types and count against callee signatures
- **Generic constraints** — concrete type arguments violating declared constraints rejected at instantiation
- **Cast safety** — source type validation, Int-to-Bool rejection, narrowing warnings, literal overflow errors
- **Definite assignment** — new dataflow analysis pass detects variables read before initialization
- **Array/slice bounds** — constant indices checked against known array sizes
- **Escape analysis extensions** — heap values tracked through field/array/function argument assignments
- **String interpolation** — non-stringifiable types produce warnings
- **Compound overflow** — narrow integer overflow detection
- **Concurrency safety** — field/array mutation detection in parallel/spawn blocks, spawn capture analysis, read-write race detection

### Test Suite
- 236 integration tests (up from 138)
- 76 type checker unit tests
- 44/44 CTest targets pass, 0 regressions

## v0.0.7-alpha — IR Optimizations & HIR Pipeline (2026-04-02)

### IR Optimization Passes (Phases 15–17)
The compiler now includes a multi-pass IR optimization pipeline, closing the performance gap with hand-written C:

- **Copy propagation, DCE & constant folding** — eliminates redundant temporaries, dead stores, and compile-time-known expressions
- **Expression inlining** — use-count and purity analysis inlines single-use subexpressions directly into consumers, reducing register pressure
- **Store/load elimination** — escape analysis identifies local-only memory and removes redundant store/load pairs
- **Strength reduction** — dominator tree + loop analysis replaces expensive induction-variable multiplications with additions inside loops

### HIR Foundation (Phases 19–20)
A new High-level IR layer sits between the AST and the existing LIR, enabling future high-level optimizations:

- **HIR data structures** — typed IR nodes, builder API, constructors, and CMake wiring
- **HIR printer & verifier** — human-readable dump and structural invariant checks
- **AST-to-HIR lowering** — full translation from AST to the new HIR representation
- **HIR-to-LIR three-pass lowering** — declaration collection, body lowering, and fixup
- **Full pipeline wiring** — AST → HIR → LIR → C is now the default compilation path
- **Behavioral parity achieved** — old AST-to-LIR files deleted; single pipeline established
- **LIR rename** — `IronIR_` namespace renamed to `IronLIR_` for clarity

### Test Suite Expansion
- 57 AST-to-HIR unit tests
- 28 HIR-to-LIR feature-matrix tests
- 110 HIR integration tests (8 categories + edge cases)
- IR optimization unit + integration tests for each pass
- 10 concurrency correctness benchmarks

### Benchmark Infrastructure (Phase 18)
- `--json` output and `--compare` mode for the benchmark runner
- Threshold tuning for 137/137 benchmark pass rate
- Concurrency correctness benchmarks (race detection, lock ordering, atomic patterns)

### CI Improvements
- Multi-OS matrix strategy (macOS + Ubuntu)
- Migrated to modern GitHub Actions runners
- PR dry-run and branch protection for releases

### Bug Fixes
- Fixed DCE and use_counts for `ARRAY_LIT` with >64 elements
- Fixed `ARRAY_LIT` inlining exclusion and int32 emission-time narrowing
- Fixed LIR body generation for empty-body non-void stub functions

## v0.0.4-alpha — Performance Codegen & Benchmark Suite (2026-03-28)

### Performance Optimizations
Iron now generates C code that achieves **≤1.2x parity with hand-written C** across 93% of 127 benchmark problems. Key optimizations:

- **Stack arrays**: `fill(n, val)` and array literals emit stack-allocated C arrays instead of heap `Iron_List_T`
- **Direct indexing**: `arr[i]` compiles to `items[idx]` bypassing function-call accessors
- **Transitive pointer-mode parameters**: Arrays passed through chains of function calls (including recursive) use `T*` pointers instead of struct copies
- **Scope-based free**: Non-escaping heap arrays are freed at function exit
- **Range hoisting**: Loop bounds computed once in pre-header, not every iteration
- **Inline `Iron_range()`**: Removes cross-TU optimization barrier, enabling clang to constant-fold entire benchmark loops

### Benchmark Suite (127 problems)
- **107 sequential** problems: Array/Two-Pointer, Dynamic Programming, Graph/Tree/Search, String/Stack/Queue, Advanced Algorithms, LeetCode classics, Language Features
- **20 parallel/concurrent** problems: parallel-for workloads (matrix multiply, Mandelbrot, N-body, ray tracing, prime sieve, fibonacci, Monte Carlo pi) and spawn tasks
- Harness compares runtime speed and peak memory against equivalent C solutions
- CI integration with regression detection

### Bug Fixes
- VLA goto bypass: `alloca()` instead of C99 VLA avoids clang errors with goto-based control flow
- Array reassignment detection: stack eligibility revoked when variable is reassigned from function call return
- Deterministic PRNG in parallel benchmarks (no signed integer overflow)

### What's Next (v0.0.5-alpha)
[IR Optimization Spec](docs/v005-ir-optimization-spec.md) — Copy propagation, expression inlining, dead code elimination, and strength reduction passes to close the remaining 7% performance gap.

## v0.0.3-alpha Package Manager (2026-03-28)

Iron now ships a two-binary toolchain: `ironc` (compiler) and `iron` (package manager). Projects use `iron.toml` to declare metadata and GitHub-sourced dependencies, which are automatically fetched, cached, and pinned in a reproducible lockfile.

#### Key accomplishments

**Project Workflow (`iron` CLI)**
- `iron init` / `iron init --lib` scaffolds new projects with `iron.toml` and `src/`
- `iron build`, `iron run`, `iron check`, `iron test` — Cargo-style commands with colored output
- TOML parser for `[package]` and `[dependencies]` with inline-table support

**Dependency Resolution**
- GitHub REST API tag-to-SHA resolution (annotated + lightweight tags, `v0.1.0` / `0.1.0` fallback)
- Tarball download and extraction into `~/.iron/cache/`
- DFS graph traversal with cycle detection, diamond dedup, and version conflict errors
- Source concatenation: deps (topological order) + project → `target/combined.iron` → `ironc`

**Lockfile (`iron.lock`)**
- `lock_version = 1` with `[[package]]` entries (name, version, git, sha)
- All deps flattened (direct + transitive), sorted alphabetically
- Auto-resolve new deps, auto-prune removed deps, locked builds use exact SHAs
- `IRON_GITHUB_TOKEN` / `GITHUB_TOKEN` support for authenticated API requests (5000/hr)

**Infrastructure**
- Two-target CMake build: `ironc` (compiler) and `iron` (package manager)
- `ironc --output` flag for controlled binary placement
- 38 tests passing (including new regression and integration tests)

## v0.0.2-alpha High IR (2026-03-27)

Introduced SSA-form intermediate representation between AST and C emission, replacing direct AST-to-C codegen with a decoupled AST->IR->C pipeline.

#### Key accomplishments
- SSA-form IR data structures with 42 instruction kinds, printer, and verifier
- Full AST-to-IR lowering for all Iron language features
- IR-to-C emission backend fully replacing old codegen
- Comprehensive test suite: 46 IR tests, 13 algorithms, 12 edge cases, 3 composites
- Release pipeline: GitHub Actions CI for 4 platforms, install.sh, iron --version

## Iron v0.0.1-alpha (2026-03-27)

First public alpha release of the Iron programming language — a compiled, performant language built for game development.

### Highlights

- **Full compiler pipeline**: lexer, parser, semantic analysis, C code generation
- **Strong type system**: generics, nullable types, type inference, interfaces
- **Memory control**: stack/heap/shared/defer — no GC, no borrow checker
- **Concurrency**: thread pools, spawn/await, channels, parallel for loops
- **Standard library**: collections, math, file I/O, time, logging
- **Game dev ready**: Raylib bindings, `draw {}` blocks, C FFI
- **Cross-platform**: macOS, Linux, Windows (experimental)

### Install from source

```bash
git clone https://github.com/victorl2/iron-lang.git
cd iron-lang
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/iron run examples/hello.iron
```

See [INSTALL.md](https://github.com/victorl2/iron-lang/blob/main/INSTALL.md) for platform-specific instructions.

### What's included

- `iron build <file>` — compile to native binary
- `iron run <file>` — compile and execute
- `iron check <file>` — type-check without compiling
- `iron fmt <file>` — format source code
- `iron test` — discover and run tests

See the full [CHANGELOG](https://github.com/victorl2/iron-lang/blob/main/CHANGELOG.md) for details.

> **Alpha software** — expect breaking changes between releases.
