# Optional borrow checker

Date: 2026-12-05. Status: implemented, with the differences listed below.

## Status

Implemented, issue #954 and its sub-issues. The reference is
[section 6.9 of the manual](../language_definition.md#69-borrow-checking);
this document is the plan it was built from, kept for the reasoning. Where
the two differ the manual is right. The differences:

- **B2** is narrower: `take()` on a list, map or set leaves it usable, a
  `nocopy` value cannot be moved out of a binding at all (`E0286`), and a
  `Box` is null after `free()`, so only task handles and heap bindings are
  consumed, and only `unwrap()` after a `Box.free()` is reported.
- **B3**: only a nullable has a payload that can be pointed into; enum and
  interface payloads cannot. `&xs[i]` is legal only as a call argument, so
  an element is borrowed for one call or one `for`.
- **B4** covers globals and `shared` objects. Channels and tasks are B7's.
- **B7** does not reject a `shared` handle by type: the counts are atomic and
  correct programs share them. It reports a writable `shared` object used by
  both threads at once, through one binding or through a second one made
  from it by name. A call from a task is read through the set of globals in
  the callee's summary.
- **Summaries** distinguish what an argument carries (`a>result`) from the
  argument's own storage (`&a>result`).
- **Strict** reports the first call out of strict code towards unverified
  code, once, not every transitive caller.
- **Cache**: one table file per package, not one file per key; summary
  inference is not cached and runs on every build; `E0381` is recomputed.
- **Not built**: folding the existing view, list and `nocopy` checks into
  the loan model (#971), and the flows listed in manual section 6.9.12.

Measured on the repository's own fixtures: all 107 programs written
to show a memory error at run time are rejected at compile time, and no
correct program is rejected other than for raw memory outside a vouched
function.

## Problem

Iron is memory-safe today, but most of the proof happens at run time. A
checked pointer carries a generation and every dereference tests it; a list
is pinned while a loop or an element pointer uses it; a second `free` fails
the same generation test. The program aborts instead of corrupting memory,
but it aborts in production, on the path that was not tested.

Some of the same mistakes are already compile errors for particular kinds of
value: views (`E0369`, `E0370`), lists (`E0328`, `E0346`), `nocopy` values
(`E0286`), heap escapes (`E0207`), a few pointer forms (`E0270`, `E0271`,
`E0330`), uninitialized `var`s (`E0314`). Checked pointers in general, frees,
arena resets, moves and threads are not covered.

## Goal

A compile-time pass that finds the mistakes the runtime would otherwise
catch. It analyzes every function on every build and records the outcome as
a **stamp**; a project or a single function chooses whether a failure is a
compile error.

What a verified function is free of:

1. no use of a value after it was freed, moved or reset;
2. no dereference of a pointer whose storage has ended;
3. no double free;
4. no read of uninitialized memory;
5. no access to invalid memory through raw pointers or casts;
6. no iterator or element-pointer invalidation;
7. no data races.

Out of scope:

- **The runtime does not change.** Generation checks, list pins, the pointer
  layout and the check-elision pass stay exactly as they are, in every build
  mode and whatever a function's stamp. The checker only adds
  diagnostics; it never removes or weakens a runtime check and it does not
  feed the optimizer. The one exception came later (#1133): a release
  build with `elide_checks = "on"` may drop the checks of fully verified
  code for rules marked eligible, and none is (manual 6.9.16).
- **Memory leaks.** `W0606` (heap value never freed) and `W0605` (arena skips
  `drop`) stay warnings, and `shared` cycles are not detected.
- Deadlocks, out-of-bounds indexing (stays a runtime panic), stack overflow,
  and the behavior of C code behind `extern`.

Because the runtime checks remain, a gap in the checker is never a memory
safety hole: the worst case is the abort Iron has today. That is what makes
it sound to ship the checker in stages and to let enforcement be switched
off.

## Turning it on and off

The analysis always runs. What is switched is **enforcement**: whether a
function that fails is a compile error.

| Layer | Form | Effect |
|---|---|---|
| Function or method | `//iron:borrow` on the line above `func` | enforced: a failure is an error |
| Function or method | `//iron:noborrow` on the line above `func` | vouched for: failures are not reported |
| Object | either hint above `object` | default for its methods, `init`, `drop` and `copy` blocks |
| Package | `borrow_check = "off"`, `"on"` or `"strict"` under `[package]` in `iron.toml` | default for the package |
| Command line | `--borrow-check[=on\|strict]` / `--no-borrow-check` on `build`, `run`, `check`, `test` | replaces the package default for one invocation |

Resolution, first match wins: hint on the function, hint on its object, the
command line, `iron.toml`, off. This gives both adoption styles: default off
with `//iron:borrow` where wanted, or default on with `//iron:noborrow` as
the escape hatch. `"strict"` is `"on"` plus the rule in "Stamps" below.

In a function that is not enforced and has no hint, failures are silent:
they are recorded in the stamp and shown by `--report-borrow`, never
printed as warnings.

- A hint that restates the default is silent, so code moves between the two
  kinds of project unchanged. Both hints on one declaration is an error.
- Lambdas, `spawn` bodies and parallel `for` bodies are part of the
  function they are written in: same enforcement, one stamp. `test` blocks
  and global initializers take the package default.
- A generic function has one enforcement setting and one stamp for all its
  instantiations.
- The package default covers `src/` and `tests/`. A vendored directory with
  its own `iron.toml` uses that manifest's setting; vendored code without a
  manifest is not enforced unless it carries hints. The prepended standard
  library is never enforced in a user's build, whatever the flags, because
  the user cannot fix it; it is analyzed and stamped like everything else
  and held to its own gate in the compiler's CI (see "Standard library").
- A single file built with `ironc` has no manifest: flags and hints only.
- `iron check --report-borrow` lists every function with its stamp, its
  summary, and for a failing one the first reason. It ends with totals per
  package (verified, vouched, unverified, foreign, fully verified), which is both
  the audit list of a default-on project and the progress meter of a
  default-off one.
- A `//iron:noborrow` on a function that passes anyway is reported there as
  unneeded.

**Manual 1.2 changes.** It says a hint never changes what type-checks. The
new wording: a hint may make the compiler reject a program, but a program
that is accepted behaves the same with its hints removed. `//iron:fusible`
is already a checked claim of this kind (it warns, `W0618`).

## Stamps

Every function, method, global initializer and test gets one of four
stamps, whether or not it is enforced:

| Stamp | Meaning |
|---|---|
| **verified** | the body passes every rule |
| **vouched** | Iron code that carries `//iron:noborrow` (its own or its object's): the author answers for it |
| **unverified** | Iron code with no hint whose body fails at least one rule |
| **foreign** | no Iron body: an `extern func` or a runtime stub implemented in C. Nothing is claimed about it |

An enforced function is either verified or the build fails, so
`unverified` only survives in code that is not enforced. The stamp keeps
apart two things a single on/off switch would merge: "nobody has made this
pass yet" and "I know this breaks the rules and I answer for it".

**Foreign code is unverified by nature and stays that way.** The checker
can say nothing about what C does, and the stamp does not pretend
otherwise: no amount of work turns `foreign` into `verified`. It is kept
apart from `unverified` only because the two call for different actions.
An unverified function is Iron code that can be fixed; a foreign one is a
boundary that can only be reviewed. What the checker does at the boundary
is limited to an assumption about arguments (the declared summary of a
runtime function of the standard library, see "Calls", or the default for
a program's own `extern func`), which is an input the checker trusts, not
a result it proved.

From the stamps the compiler derives one more fact over the call graph: a
function is **fully verified** when it is verified and all the Iron code
it can reach is verified or vouched. An interface call counts every
implementor. A call through a function value counts every function and
lambda of that type whose value is taken anywhere in the program. This is
the whole-program guarantee, and it is a statement about Iron code only: a
fully verified function cannot reach a dangling pointer, a double free, an
invalidated iterator or a race in Iron code, except through code somebody
explicitly vouched for. Foreign code it reaches is outside the claim, and
`--report-borrow` lists it (which foreign functions, and whether they are
the runtime or a user's `extern`) so the boundary is always visible.

`borrow_check = "strict"` enforces it: in an enforced function, a call that
can reach an unverified function is an error naming that function.
Foreign functions are allowed, since otherwise no program could print;
the control on them is B5, which lets a user's `extern` be called only
from a vouched function. `"on"` does not require any of this, so a project can enforce its own code while still
calling dependencies that have not been brought to pass.

One mistake is reported once. A function that fails where the checker is
enforced already has its own error, so its callers get no `E0381` for it;
and when a strict function is reported, the strict functions that call it
are not. What `E0381` marks is the first call out of strict code on the
way to a function that is not verified and not enforced: a vendored
package that does not check itself, a library whose stub records an
unverified stamp. The fully verified fact and `E0381` are recomputed on
every build from the stamps and are not part of a cached result. Calls the
compiler inserts are followed: `to_string()` in an interpolation and a
deferred call are calls in the tree; `drop`, `copy`, and `hash` and
`equals` of a Map or Set key are taken from the types of the function's
expressions.

**Stamps and summaries travel with the code.**

- Vendored source is compiled with the package, so its stamps and
  summaries are computed directly.
- A `type = "lib"` package is consumed through its generated `.iron-stub`,
  which has no bodies. The stub's second line states the format version
  (`-- iron-stub-borrow: 2`), and above each `pub` signature the build
  writes `//iron:stamp` with the stamp (and ` full` when the function is
  fully verified) and, when it is not the default, `//iron:summary` with
  the inferred summary (see "Calls"). The consumer reads those lines
  instead of analyzing a body, and reports the function with that stamp.
- A stub without the lines (an older compiler) is read as before: its
  functions are foreign, with the default summary (borrows its arguments
  for the call, keeps nothing). A stub of a newer format than the compiler
  reads is treated the same way, with one warning.
- A change to a `pub` function's stamp or summary is therefore a change to
  the library's interface. `--report-borrow` on the library shows it, and
  the stub diff makes it visible in review.

## Model

The checker tracks **loans**. A loan is a reference to a **place** (a local
or global, optionally followed by fields; the elements of a list or fixed
array count as one place) that some value is holding.

Loans are created by an implicit address taken for a checked pointer target, by `view()` / `view_mut()` / `bytes()`, by a `for` loop over a
collection (for the duration of the loop), by a closure or `spawn` that
captures a list or `nocopy` value as a borrow, and by a method called on a
place with a pointer receiver.

A loan is **carried** by any value that can hold the pointer: a pointer or
view binding, an object with a pointer field, a list of pointers, an enum
payload, an interface value, a closure, a task handle. Storing a carrier in
another value makes that value a carrier too. Carriers are tracked per
binding; an aggregate is one carrier (no per-field precision in v1).

A loan is **live** from its creation to the last point where one of its
carriers may still be used. This is computed by flow analysis over the
function body (branches joined, loops to a fixed point), not lexically.
Two refinements:

- a carrier whose type has a `drop` block is live until its binding is
  destroyed, because `drop` may dereference;
- `defer` bodies are treated as running at every exit of their block, before
  the block's locals are destroyed, which is the manual's order.

Every place has an **origin**, and each origin has events that end it:

| Origin | Ends at |
|---|---|
| a global | never |
| a parameter, or anything reached through one | never within the body |
| a local | the end of its block, in reverse declaration order |
| a captured `var` (a cell) | treated as its declaring local |
| a `heap` binding | `free` |
| an arena value | `reset()`, `restore()` to an earlier point, the arena's end |
| a field of a `shared` object reached through handle `h` | `h` going out of scope or being reassigned |
| a list element | any structural change of the list (below) |

A **structural change** of a list is anything that can move or remove its
elements: `push`, `insert`, `remove`, `pop`, `clear`, `take`, reassigning
the list binding, or passing it to a `var` parameter of a function whose
summary says it does one of these. Writing an element (`xs[i] = v`) is not
structural.

## Rules

A function is verified when its body breaks none of these. Proposed codes,
from the free range after `E0372` (to be confirmed free when each lands):

| Code | Rule |
|---|---|
| `E0373` | both `//iron:borrow` and `//iron:noborrow` on one declaration, or an invalid `borrow_check` value |
| `E0374` | B5: raw memory or a direct `extern` call in a verified function |
| `E0375` | B2: use of a consumed binding |
| `E0376` | B1: a loan outlives its origin |
| `E0377` | B3: structural change while borrowed |
| `E0378` | B4: a non-static loan stored in a long-lived place |
| `E0379` | B7: a task captures or sends a value that is not sendable, or writes a captured `var` |
| `E0380` | B7: unsynchronized access to a mutable global from a task |
| `E0381` | `"strict"`: a call can reach an unverified function |
| `E0382` | `//iron:summary` outside the standard library and library stubs; a malformed `//iron:summary` or `//iron:stamp`, or one on a declaration it does not apply to |

**B1. A loan does not outlive its origin.** An origin may not end while a
loan of it is live. This covers a pointer to a local kept past its block, a
pointer into a heap value used after `free`, an arena value used after
`reset`, and a pointer into a `shared` object used after its handle is gone.
It replaces `dangling stack pointer` and `stale pointer dereference` aborts.

**B2. A consumed binding is dead.** `free x` consumes a heap binding, and
`await h` or `h.take()` consumes a task handle. Any later use on any path,
including a second `free`, is an error unless the binding was assigned
again. A `Box` is null after `b.free()`, so only `b.unwrap()` after it is
an error. `leak x` does not consume, and neither does `take()` on a list,
map or set, which leaves it empty and usable. A `nocopy` value cannot be
moved out of a named binding at all (`E0286`), so there is nothing to
track for it. A second `await` or `take()` on a handle stays `E0325`,
which is an error on every build.

**B3. No structural change while borrowed.** A list may not be structurally
changed while a loan of its elements is live, by the function itself or by
one it calls. A binding that holds a nullable may not be set to a value
that may be null while a loan into its payload is live. Only a nullable has
a payload that can be pointed into: the payload of an enum is reached by a
`match`, which binds copies, and an interface value has no fields. This is
iterator invalidation and replaces the `list changed while a pointer to one
of its elements is in use` abort.

**B4. Long-lived places hold only static loans.** A global, a field of an
`shared` object, a channel, a closure that escapes and a task that is not surely
awaited may only receive a carrier whose loans are all of globals. Anything
else could outlive the origin with no way for the checker to follow it.

**B5. Raw memory is confined to vouched functions.** A verified function
may not mention `*unchecked T`, `*unchecked Void`, `Ptr.cast`, or `Box.unwrap()`, and
may not call an `extern func` directly. These go in a `//iron:noborrow`
function, which then plays the role of an `unsafe` block.

**B6. Initialization.** No new analysis: `E0314` already covers `var`s and
`init` already has to assign every field. With B5 there is no other way to
obtain uninitialized memory in a verified function.

**B7. Threads.** See "Threads" below.

What the rules deliberately do not include is Rust's "shared or mutable,
never both". Iron does not need it for memory safety: a plain write through
one pointer cannot invalidate another pointer to the same storage, and the
writes that can (B3) are listed. Data-race freedom comes from B7 instead.
This keeps `shared` shared mutation, and code such as the manual's
`val h = c.handle(); c.n = 5; println("{h}")`, verifiable.

## Calls

There is no lifetime syntax. Instead the compiler infers a **summary** for
every Iron function, whatever its stamp, by a whole-program fixed point in
the style of `effects.c`. Per parameter (including `self`):

- `to_result`: the result may carry a loan passed in or derived from it;
- `to_param(j)`: it may be stored in something reached from parameter `j`;
- `escapes`: it may be stored in a long-lived place (B4);
- `restructures`: a list reached from it may be structurally changed;
- `resets`: an arena reached from it may be reset or restored.

Per function: the element types of shared lists (reached through `shared`
handles or globals) it may restructure, whether it reads or writes mutable
globals, and whether it starts a task it does not await.

At a call the summary is applied to the arguments:
`to_result` makes the result a carrier of the argument's loans, `escapes`
triggers B4, `restructures` and `resets` trigger B1/B3 against live loans.

- An interface method call uses the join of all implementors' summaries.
- A lambda literal passed directly to a callee that only calls it is checked
  inline as part of the caller. Any other function value is pessimistic for
  what it captures and what it is given.
- A function with no Iron body (an `extern func`, a runtime stub of the
  standard library, a library stub) has a **declared summary**: the hint
  line described under "Stamps", written by hand for the runtime stubs of
  the standard library and generated for library stubs. Without one it
  gets the default: it borrows its arguments for the call and keeps, ends
  and restructures nothing. A user `extern func` always has the default:
  summaries are inferred for Iron code and declared only by the standard
  library (#1132). The trust is placed where B5 already forces an explicit
  `//iron:noborrow`: that function's summary is inferred from its body,
  with the extern taken as `none`, and its author answers for the
  boundary.

**Declared summary syntax** (proposed). One hint above a bodyless
declaration, items separated by commas, parameters referred to by name:

```iron
//iron:summary value>self, restructures(self)
func push(value: T) {}

//iron:summary self>result
readonly func view() -> View[T] {}
```

| Item | Meaning |
|---|---|
| `a>result`, `a>self`, `a>b` | loans carried by `a` may end up in the result, in `self`, in parameter `b` |
| `&a>result`, `&a>self`, `&a>b`, `escapes(&a)` | a loan of `a` itself (the receiver, a `var` argument) may end up there; a pointer or view parameter needs no `&`, the pointer is what it carries |
| `escapes(a)` | `a` may be stored in a long-lived place |
| `restructures(a)` | a list reached from `a` may be structurally changed |
| `resets(a)` | an arena reached from `a` may be reset or restored |
| `restructures-shared(T)` | a shared list with element type `T` may be structurally changed |
| `globals(r: g h)`, `globals(w: g h)` | may read, or write, the named globals (what inference produces) |
| `globals(r)`, `globals(w)`, `globals(rw)` | reads or writes mutable globals it does not name |
| `detaches` | starts a task it does not await |
| `none` | the default, stated explicitly |

`//iron:summary` is accepted only in standard library sources, on a
function without an Iron body, and in a `.iron-stub` (`E0382` elsewhere,
above a user's `extern func` included, #1132). Which file is standard
library is decided by what the driver prepended, not by the file name. A
generated library stub additionally carries `//iron:stamp verified`,
`vouched` or `unverified`, with ` full` appended when the function is fully
verified, and the stub's first line gains a format version.
- Diagnostics that depend on a summary name the line in the callee that
  causes it ("`Slot.set` keeps its argument in `self`, slot.iron:12"), and
  `--report-borrow` prints the summaries.

The existing view rule (a function returns a view only from its single
view, String or list parameter, `E0369`) is unchanged.

## Verified and unverified code together

A function is analyzed against its own body and the summaries of what it
calls. An unverified or vouched function is summarized too, but its body
may break the rules, and a foreign one has no body to look at, so it can hand a verified caller a pointer that is
already dead, or leave one in a global. The checker cannot see that; the
runtime check reports it as today.

So there are two levels of guarantee, and the stamp says which one holds:

- **verified**: the function does not itself create a dangling pointer, a
  double free, an invalidated iterator or a race;
- **fully verified**: no Iron code it can reach does either, apart from
  vouched code. Foreign code is outside both levels.

## Threads

The body of a `spawn` or a parallel `for` may capture only:

- a value it receives its own copy of and that is **sendable**: no checked
  pointer and no `shared` handle anywhere inside it, computed structurally from
  the type's fields;
- `Mutex`, `RWLock`, `Channel`, `Arena` and the `atomic` types;
- a `shared` handle inside a `Mutex` or `RWLock`;
- a list or `nocopy` value as a read-only borrow when the task is surely
  awaited (the existing rule), whose elements are sendable.

A captured `var` that either side writes is an error (`W0604` today), and so
is calling, from a task body, a function whose summary writes a mutable
global, or reads one that is written anywhere in the program outside a lock.
A value sent on a channel must be sendable. `E0208` is unchanged.

This is the largest piece and the last to be built.

## Iterator invalidation

Guaranteed in verified code, by B3 plus the summaries:

- Direct changes to the iterated list in the loop body are `E0346` already.
- A change through a call (`helper(var xs)` in the body, a method on the
  object that owns the list, a closure) is caught by `restructures`.
- For a list the checker cannot name uniquely, that is one reached through
  a `shared` handle, a global or a pointer, aliases are unknown. While such a
  list is iterated or one of its elements is borrowed, the body may not
  restructure, or call anything that may restructure, a shared list of the
  same element type. The fix the diagnostic suggests is the manual's:
  iterate `xs.copy()`, or use an index loop.

The last rule is by type, so it rejects some loops that are in fact fine.
The runtime pin stays as the backstop for callees that are not verified.

`Map` and `Set` iteration get the same rule once their mutation-during-
iteration behavior is confirmed (see open questions).

## Running on every build

Because every function is analyzed on every build, the pass must cost
close to nothing when little has changed. The compiler has no analysis
cache today (the comptime cache was removed), so this is new.

**Unit of caching: one function**, or one group of mutually recursive
functions. What is cached is the whole result: stamp, summary and the
diagnostics, so a cache hit replays the same errors without re-analysis.
Diagnostic positions are stored relative to the function's first line, so
moving a function in its file does not invalidate it.

**Key.** A hash of everything the result depends on, and nothing else:

- the function's own tokens, comments excluded but `//iron:` hints
  included, so reformatting does not invalidate;
- for every declaration it names: the signature of each callee, and for
  each type the facts the rules read (fields and their types, `nocopy`,
  whether it has `drop`, whether it is sendable);
- the stamp and summary of each direct callee, and for an interface call
  those of every implementor;
- for the thread rule, the program-wide facts it reads (which mutable
  globals are written outside a lock);
- a version number of the rules, bumped whenever a rule changes.

**Early cutoff.** A caller depends on a callee only through the callee's
stamp and summary, never its body. Functions are processed callees first.
When a body is edited, that function is re-analyzed; if its stamp and
summary come out the same, no caller's key changes and nothing else runs.
Most edits stop there. Only an edit that changes what a function does with
its arguments spreads to its callers, and then only as far as summaries
keep changing.

**What is recomputed every time**, because it is cheap and global: the
call graph, the processing order, and the fully-verified fact.

**Storage.**

- In a package, one table file under `target/.iron-cache/borrow/`, holding
  every result by key. It is read once per run and, when a result was
  added, written to a temporary file and renamed into place, because builds
  and checks of the same package may run at the same time. A file per
  result was the first plan; a clean function's result is 20 bytes, and
  opening some hundreds of files costs more than analyzing the functions.
- The standard library needs nothing special: its functions hash the same
  in every build of a given compiler, so they are analyzed once per cache.
- A single file built with `ironc` uses no disk cache.
- The language server keeps the same table in memory and never touches the
  disk, matching the existing rule for analysis in LSP mode. An edit
  re-analyzes the function being typed in and whatever the cutoff lets
  through.

**Safety of the cache.** It is an optimization only. A missing, unreadable
or wrong-version entry is recomputed; `--no-borrow-cache` ignores it; and a
CI job builds the test corpus with and without the cache and requires
identical stamps, summaries and diagnostics.

**Budget.** The cold and warm cost are measured on a fixed corpus (the
standard library plus `examples/`), and the numbers are recorded with the
pass. As measured with rules B1, B2, B3, B5 and B7 and summary inference
in place (Linux x86-64 on a busy machine, medians of 15 runs, a program
importing every standard library module but raylib: 748 units, 378 of them
with a body): the whole pass takes 4.9 ms of a 50 ms `ironc check`.
Inferring the summaries is 1.9 ms of that; it is a whole-program step and
runs on every build, cached or not, because the keys read its result. With
the cache a cold run takes 6.0 ms and a warm one 3.8 ms (2 functions
analyzed, 376 loaded), so the rules themselves go from about 2.9 ms to
about 1.9 ms of key computation and table reading. On small programs the
difference is within the noise (`examples/http_crud/server.iron`: 0.43 ms
without, 0.42 ms warm, 0.71 ms cold). What would move the warm number
further is caching the inference, which needs keys that do not depend on
it. Two existing gates must keep
passing with the pass on: the LSP latency gate (`slos.yml`), since the pass
runs in the language server, and the CLI/LSP parity gate (`parity.yml`),
since a replayed diagnostic must be identical in both.

## Standard library

Making the standard library pass is part of this work, not a follow-up:
every program calls it, so its stamps decide what "fully verified" and
`"strict"` are worth.

A survey of `src/stdlib/*.iron` today (by pattern match, so approximate):
about 1,400 functions in 34 files, of which about 1,030 are runtime stubs
with no Iron body (692 of them in `raylib.iron`) and about 375 are written
in Iron (mostly `json.iron`, `url.iron`, `mysql.iron` and the kernels).
Raw pointers appear in four files: `ptr.iron`, `box.iron`,
`concurrency.iron`, `mutex.iron`. The two groups need different work.

**Functions written in Iron: make them verified.**

- The target is every one of them verified. Where one fails, the code is
  changed to pass, not hinted.
- Where raw memory is really needed, it is moved into the smallest possible
  helper marked `//iron:noborrow`, with a comment saying what the caller
  must guarantee, so the function around it can be verified.
- `Box` and `*unchecked Void` are the raw primitives and stay vouched or foreign. Verified code
  can still create, test and free a `Box`; only `unwrap()` is closed to it
  (B5).

**Runtime stubs: foreign, with a reviewed summary.** These are C, so they
are stamped `foreign` and will stay so; there is no compliance to reach.
The work here is not to make them safe but to make sure callers are told
the truth about what they do with their arguments:

- Each stub is read against the default summary. The ones that do not fit
  get a declared summary. Known in advance: the structural list, map and
  set methods (`restructures`), everything that stores its argument
  (`push`, `put`, `Channel.send`, the `Mutex` and `RWLock` constructors),
  everything that returns a borrow (`bytes`, `view`, `view_mut`, `slice`),
  and anything that keeps a callback or starts a thread.
- A wrong declared summary is the one way the checker can accept a program
  that then aborts, so each declared summary gets a fixture that the
  checker must reject and that, built unenforced, hits the runtime check.
- `raylib.iron` is an FFI binding and is audited last; its stubs that take
  pointers are the ones to read.

**Order.** By how much code depends on the module: the core types (string,
list, map, set, int, float, math, hashable); then io, os, time, log,
encoding, url, json; then the concurrency modules (channel, mutex, rwlock,
atomic, arena, concurrency, box, ptr); then net, http, websocket,
crypto, mysql; raylib last.

**Gate.** The compiler's CI runs `--report-borrow` over the standard
library and compares the totals with a committed baseline: the number of
unverified functions may not rise and the number of verified ones may not
fall. Foreign functions are counted separately and are not part of the
target. When unverified reaches zero the comparison becomes a hard
requirement. Each rule stage below is finished only when the standard
library is back at its baseline under the new rule.

**What cannot be reached, and should not be claimed.** Roughly three
quarters of the library is C and stays foreign however much work is done,
so "fully verified" for a user program always means "the Iron code,
apart from the runtime and any C it links". The measure of progress is
the Iron-bodied functions verified and the stub summaries reviewed; the
foreign count is reported, not driven down.

## Implementation

The pass is `src/analyzer/borrow.c`, an AST pass like `view_check.c`,
because `iron check` and the language server stop after analysis and the
errors must appear there. It runs after `iron_view_check`, so resolved
types, capture sets and "callee only calls it" facts are available.

Stages, each of which ships on its own:

1. **Switches and stamps.** The two hints (parser, `IRON_HINT_*`), the
   manifest key, the flags, enforcement resolution, the stamp on every
   function (`verified`, `vouched` or `foreign` while there are no rules),
   `--report-borrow`, the manual 1.2 wording.
2. **B5.** Syntactic; no flow analysis. First rule that can produce
   `unverified`. Standard library: raw memory moved into vouched helpers;
   the baseline and its CI gate are created here.
3. **Flow framework, the cache, and B2.** Per-function analysis over the
   structured AST with branch joins, loop fixed points, `break` /
   `continue` / `return` and `defer`. The per-function cache and its key
   go in here, before there is much to cache, so every later rule is
   written against it. First client: consumed bindings. Build-time budget
   measured. Standard library: Iron-bodied functions pass B2.
4. **Loans within a function: B1, B3, B4** for callees treated
   pessimistically. Standard library: Iron-bodied functions pass; the
   declared-summary hint is parsed and the core types' stubs are audited.
5. **Summaries.** The fixed point, interface joins, inline lambdas, early
   cutoff through summaries; B1, B3 and B4 become precise across calls.
   Stamps and summaries written to and read from `.iron-stub`. Standard
   library: the remaining stubs audited, raylib last.
6. **Fully verified and `"strict"`.** Standard library: no unverified
   function left, and the gate becomes a hard requirement.
7. **B7.** Sendability and the global-access bits. Standard library: the
   concurrency modules pass, and foreign stubs that start threads or keep
   callbacks have that in their declared summary.
8. **Fold in.** `view_check.c`'s E0369/E0370 and the capture rules for
   lists and `nocopy` become clients of the loan model where that removes
   duplicate logic, with their codes and messages unchanged.

## Tests

- `tests/compile_fail/borrow/`: one fixture per rule and per origin kind,
  each also present as an accepted near-miss.
- **Trap corpus.** Every fixture under `tests/integration/v4/` that expects
  `stale pointer`, `dangling stack pointer` or `list changed while` (about
  95 files mention one of these today, most in `regressions/`) is compiled
  with `--borrow-check`. Each
  must be rejected at compile time or be listed, with a reason, in an
  allowlist of traps only reachable through vouched or foreign code. The allowlist
  is the measured gap.
- **Acceptance corpus.** Every manual doctest and every program under
  `examples/` is compiled with `--borrow-check`. Rejections are reviewed
  once and recorded; after that a new rejection fails CI.
- Enforcement resolution: a matrix of hint, object hint, flag and manifest.
- Stamps: fixtures for each of the four stamps, for fully verified through interface
  calls and function values, and for `"strict"`.
- Standard library: the baseline gate, and one rejecting fixture per
  declared summary.
- Library round trip: build a `lib` package, check the stub's generated
  lines, consume it; and consume a stub with the lines removed.
- Cache: cached and uncached runs agree on the whole corpus; an edit that
  keeps a summary re-analyzes one function; an edit that changes it
  re-analyzes the callers; reformatting re-analyzes nothing. The pass
  reports how many functions it analyzed so these can be asserted.
- All existing tests pass with enforcement off, which proves the default
  build reports nothing new.

## Rejected

- **Lifetime parameters in signatures.** Precise and stable across edits,
  but it is new syntax on every pointer-returning function and on every
  object that holds a pointer.
- **A fixed elision contract instead of inferred summaries** (a result may
  only borrow from `self` or a single pointer parameter; nothing else may
  be kept). Predictable, but it rejects setters that keep a pointer and
  two-parameter helpers, and it cannot describe unverified callees at all.
- **A stamp with no summaries.** One bit is enough only if "verified" means
  "verified against the fixed contract" above, with the same loss.
- **Analyzing only enforced functions.** Cheaper, but then nothing is known
  about the rest: no stamps for dependencies, no progress measure, no
  fully-verified guarantee.
- **Shared-or-mutable exclusivity.** Not needed for memory safety here (see
  Rules) and incompatible with `shared`.
- **Using proofs to drop runtime checks.** Out of scope for the checker
  itself; added later behind `elide_checks`, off by default and with no
  rule eligible (#1133, manual 6.9.16).
- **A `checked` keyword on `func`.** Costs a keyword and a formatter and
  grammar change for what a hint expresses.

## Known gaps and open questions

- **Summaries act at a distance.** Editing a function body can produce an
  error in a caller. The mitigations are the callee line in the diagnostic
  and `--report-borrow`, and, since #1134, contracts: a package commits
  the stamps and summaries of its public functions in `iron.borrow`,
  written by the compiler, calls from another package (or, by a setting,
  another file) are checked against them, and a body that goes beyond its
  contract is an error at that function (manual 6.9.17). Within a package
  summaries still act at a distance by default.
- **Aggregate carriers.** One loan set per binding means storing a pointer
  in one field makes the whole object a carrier. Per-field tracking can be
  added if the acceptance corpus shows it is needed.
- **`Map` and `Set`.** What the runtime does today when a map or set is
  changed while iterated has to be confirmed before the rule is written.
- **Foreign code is outside every guarantee.** About 1,030 standard
  library functions are C, and so is anything behind a user's `extern`.
  Their declared summaries are reviewed by hand and tested by fixture, not
  proven, and what they do internally is not examined at all.
- **Changing library code to pass.** Rewriting an Iron-bodied library
  function for the checker can cost speed. Each such change goes through
  the existing benchmarks, and a function where the rewrite is measurably
  slower is a candidate for a vouched helper instead.
- **Cost of a wide summary change.** Changing the summary of a function
  called from everywhere re-analyzes all its callers once. Expected to be
  rare; the analyzed-function count makes it visible.
- **Precision for shared lists** is by element type (see Iterator
  invalidation).
