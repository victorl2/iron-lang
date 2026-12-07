# Borrow checking: invariants

What a `verified` stamp says about a function (manual 6.9), and which part
of the implementation keeps each part of it. The design, with the reasons
for what was left out, is `docs/plans/2026-12-05-borrow-checker-design.md`.

## The guarantee

A function stamped `verified` does not, in its own body, do any of the
following, as far as the flows listed under "Not followed" allow:

1. obtain raw memory or call C directly (B5, `E0374`);
2. use a binding after it was freed, awaited or taken (B2, `E0375`);
3. use or return a value that borrows from storage that has ended, or
   leave one in storage of its caller (B1, `E0376`);
4. change a list, a map or a set, itself or through a function it calls,
   while it is iterated or one of its elements is held by a call (B3,
   `E0377`);
5. store a value that borrows from a local in a global or an `rc` object
   (B4, `E0378`);
6. share with another thread a value that is not safe to share, or reach a
   mutable global from a task without a lock (B7, `E0379`, `E0380`).

It says nothing about what the function calls, beyond the callee's
summary, and nothing about foreign or vouched code. *Fully verified*
(`Iron_BorrowFunc.fully_verified`, computed by `borrow_reach.c` after the
rules on every build) adds that no Iron function reachable through calls is
unverified; `strict` reports the first call out of strict code that breaks
it (`E0381`). `E0381` is emitted directly, not through the door of I2: it
is never cached and does not change the caller's stamp. Calls the compiler
inserts are edges too. `to_string()` of an interpolation and a deferred
call are nodes of the tree. `drop`, `copy`, and `hash` and `equals` of a
Map or Set key have no node: a unit gets one edge to each such block of
every type one of its expressions has (`type_units`, through fields,
elements, payloads and handles), anchored at the first expression of that
type. A new inserted call (an operator method, an iterator protocol) needs
an edge there. The report's foreign boundary is the set of bodiless
functions reached from the package, built-in functions included
(`Iron_BorrowResult.foreign`), and each function's own bodiless callees
(`Iron_BorrowFunc.foreign_calls`). The checker never
removes or weakens a run-time check: `POINTER-SAFETY.md` holds whatever a
stamp says.

## I1. Analysis and enforcement are separate

Every unit (function, method, test block, global initializer) is analyzed
on every build, whatever the settings. `borrow_config.c` resolves one
enforcement per unit (hint, object hint, command line, manifest, off), and
`iron_borrow_violation_labeled` in `borrow.c` is the only place that turns
a violation into a diagnostic: it does so only for an enforced unit, and
otherwise records the first violation with the stamp. A rule never looks at
the enforcement, so a function's stamp does not depend on the flags it was
built with, apart from `vouched`.

## I2. A rule reports through one door

Rules (`borrow_raw.c`, `borrow_consume.c`, `borrow_loans.c`,
`borrow_structural.c`, `borrow_threads.c`) are called from `run_rules()`
in `borrow.c` and report only through `iron_borrow_violation[_labeled]`.
This is what lets the cache replay a function's violations without running
the rules, and what keeps `ironc check` and the language server identical.

One bug gets one report. Where two rules could both report a store, the
more specific one does, and the other stays silent:

| Store | Reported as | Not as | Pinned by |
|---|---|---|---|
| a view kept in a field, a global or an `rc` object | `E0369`, on every build | `E0378` (`report_long` returns for a view and for an object with a view field) | `longlived_stored_view`, and every `E0369` fixture in `borrow_corpus.sh` |
| a pointer to a local sent on a channel, also when the channel is a global or outlives the local | `E0379` (B7) | `E0378`, `E0376` | `longlived_channel_send`, `thread_send_pointer`, `longlived_global_channel_send`, `longlived_channel_outlives_local` |
| a pointer to a local captured by a task that is not awaited | `E0379` (B7) | `E0378` | `longlived_unawaited_task`, `thread_capture_pointer` |
| a list given a second owner, a `nocopy` value captured | `E0328`, `E0286`, on every build | `E0378` | `borrow_corpus.sh` |

The loan rule does not follow a channel as the holder of a pointer or a
view sent on it when the thread rule reports that send
(`iron_borrow_send_crosses_threads`). So a channel that is itself a global
(`longlived_global_channel_send`) and a channel that outlives the local
whose address it was sent (`longlived_channel_outlives_local`) are `E0379`
only, not also `E0378` or `E0376`. A channel that never leaves its thread
is not reported by B7 and is followed like any other holder.

## I3. One traversal order

The rules that follow values through a function are clients of
`borrow_flow.c`. The engine owns the order of evaluation, the joins at
branches, the loop fixed points, and the exits of a block: deferred
statements run at every exit, then the block's locals end in reverse order
of declaration, on fall-through, `return`, `break` and `continue`. A rule
that walked the tree on its own would have to get these right again.
A client must not report while `iron_flow_final()` is false: the state of
a loop body is not final until the fixed point is reached.

## I4. A call is read through the callee's summary only

`borrow_loans.c` reads a call through `call_effect`, which reads the
callee's entry in the summaries table (`borrow_summary.c`): declared with
`//iron:summary` or inferred by `borrow_infer.c`. Three facts
beyond the flows are part of the summary's text as well, so they survive a
library stub: for a
parameter that holds a function, whether the body may call it and which
other parameters it may use afterwards (`calls(f: a b)`, read off the body
by `borrow_callorder.c`, read by B1 at a call that is given a lambda);
whether a self-guarding global is reached (`globals(guarded)`, read by the
`rc` rule: a place a second handle could be put); and whether a pointer to
a list element was left in a parameter's storage (`stale(a)`, recorded by
`settle_elements` and `report_long` in inference, applied by `apply_call`
as a "may" dangle of the argument's row). A call resolves to a
function, a method of the receiver's type, the `init` of a constructed
type or, for a type of the runtime, its `new` stub (`Mutex(v)`), and for a
list to a method the library declares (`func [T].map`). A pointer passed
to a parameter of a generic type is the value itself: what the summary
says the value carries includes what the pointer points to. Built-in methods with
no declaration to carry a hint (`push`, `view()`, `bytes()`) are handled in
the rules themselves; `borrow_builtins.c` holds their summaries as a table
that no rule reads yet. A declaration of a library stub carries the stamp
and summary its library's build wrote (`borrow_stub.c`); no rule runs on
it. B3 is the exception to "summary only", and both of its readings of a
callee's body are part of the cache key: whether the callee only calls a
function parameter (`iron_borrow_param_only_called`), and which lists the
callee changes, as paths from its parameters, receiver and globals
(`borrow_structural.c`).

Inference runs the same loan analysis as B1 with the parameters as
origins, callees before callers, recursion groups until nothing changes.
Summaries only grow during that fixed point, which is why it terminates.

A summary also carries the globals the function may read and may write, as
two sets of declarations sorted by name (`read_globals`,
`written_globals`), each entry with the function whose body touches the
global; `--report-borrow` prints them as `globals(r: g h)` and
`globals(w: g h)`. A global that guards itself (a lock, a channel, an
atomic) is never listed. A call adds the callee's sets to the caller's, so
the set of a function covers everything it can reach through calls that
have a summary. The flags `reads_globals` and `writes_globals` are what a
declared `globals(r|w|rw)` states: globals the summary cannot name. B7
reads all of it for a call made by a task (`check_call_globals` in
`borrow_threads.c`): a written global is `E0380`, a read one is `E0380`
when some function writes it (the program-wide scan `build_written`, whose
hash is in the key of every function that starts a task). The names and
the touching function are part of the summary's signature in the cache
key.

## I5. Silence over a guess

Where a rule cannot decide, it does not report. A report on a correct
program is a bug; a missed report is a documented gap, and the run-time
check still catches it. The gaps are listed below and in the manual
(6.9.12). This is tested, not scanned by hand:

| Gate | What it holds |
|---|---|
| `tests/integration/borrow_corpora.py` (`test_borrow_corpora`) | every `.iron` file under `tests/` and `examples/` under `--borrow-check=on`: the trap corpus (`borrow_corpora/traps.txt`: each fixture written to show a memory error, with the codes reported or the reason it is missed) and the acceptance corpus (`rejections.txt`: every correct program that is rejected, with its class). A changed report fails until the manifests are regenerated with `--update` |
| `tests/integration/borrow_stdlib_gate.py` (`test_borrow_stdlib_gate`) | no standard library function unverified, verified counts per module not below `borrow_stdlib/baseline.txt`, the vouched list pinned, every module covered |
| `tests/integration/borrow_stdlib_summaries.sh` and `tests/compile_fail/borrow/stdlib/` | the declared summaries of the runtime stubs: their number and text, and one rejected program per declaration. The review behind them is `docs/dev/BORROW-STDLIB-STUBS.md` |
| `tests/integration/borrow_tsan.sh` (`test_borrow_tsan`, and a step of `tsan.yml`) | every thread fixture B7 accepts, built with the thread sanitizer and run: no report. Skipped where the C compiler has no usable libtsan |
| `tests/integration/borrow_cache_corpus.sh` | I6 |
| `tests/integration/borrow_strict.sh` | `E0381`: one report per mistake, and none under `on` |
| `tests/integration/borrow_stub.sh` | a library built, its stub's stamps and summaries, and a consumer checked against them, strict included. `globals(guarded)` is read from a rewritten stub: a library build does not prepend the standard library (`emit_archive` in `src/cli/build.c`), so a library cannot hold a `Mutex` or an atomic itself and no built stub states that item yet |
| `tests/integration/borrow_corpus.sh` | the accepting fixtures under `strict` |

## I6. The cache changes nothing

A cached result is the list of a function's violations, keyed on
everything the rules read (`borrow_cache.c`; the inputs are listed in
`docs/compiler_architecture.md`). Replaying it goes through the same door
as I2, under the current enforcement. `tests/integration/
borrow_cache_corpus.sh` requires identical reports and diagnostics
uncached, cold and warm for every borrow fixture. A change to a rule, to
the summary format or to what a rule reads must bump
`IRON_BORROW_RULES_VERSION`.

## Cost

`scripts/bench_borrow_check.py build/ironc --markdown` measures the pass
on a fixed corpus: the two standard-library fixtures (every module
imported) and every program under `examples/`. Times are milliseconds,
medians of 9 runs of `ironc check` with a release build on Linux x86-64
(24 cores, load average about 22 from other jobs while it ran). The pass
columns are the CPU time of the borrow pass alone, summary inference
included; "check" is the wall time of the whole process.

| Program | Functions | Check, off | Pass, no cache | Pass, cold | Pass, warm |
|---|---|---|---|---|---|
| `borrow_stdlib/all_modules.iron` | 388 | 53.1 | 6.35 | 11.17 | 3.76 |
| `borrow_stdlib/raylib.iron` | 34 | 17.3 | 0.59 | 1.02 | 1.06 |
| `examples/http_crud/client.iron` | 14 | 5.1 | 0.25 | 0.42 | 0.27 |
| `examples/http_crud/client_verify.iron` | 14 | 3.9 | 0.21 | 0.37 | 0.24 |
| `examples/http_crud/server.iron` | 32 | 9.7 | 0.65 | 0.98 | 0.59 |
| `examples/model_viewer/model_viewer.iron` | 34 | 23.2 | 1.01 | 1.39 | 1.16 |
| `examples/networking/file_operations.iron` | 5 | 3.9 | 0.23 | 0.44 | 0.29 |
| `examples/networking/http_keep_alive.iron` | 18 | 5.1 | 0.38 | 0.65 | 0.42 |
| `examples/networking/https_client.iron` | 17 | 4.4 | 0.34 | 0.57 | 0.39 |
| `examples/networking/https_server.iron` | 17 | 5.0 | 0.41 | 0.65 | 0.44 |
| `examples/networking/rest_server.iron` | 18 | 5.9 | 0.44 | 0.71 | 0.47 |
| `examples/networking/websocket_client.iron` | 17 | 5.5 | 0.41 | 0.64 | 0.44 |
| `examples/networking/websocket_echo_secure_server.iron` | 18 | 5.8 | 0.50 | 0.80 | 0.53 |
| `examples/networking/websocket_echo_server.iron` | 18 | 5.7 | 0.48 | 0.79 | 0.51 |
| `examples/pong/pong.iron` | 34 | 39.8 | 1.15 | 1.79 | 1.25 |
| `examples/post_fx/post_fx.iron` | 34 | 26.4 | 1.13 | 1.54 | 1.20 |
| `examples/raylib_showcase/raylib_showcase.iron` | 34 | 24.8 | 1.28 | 1.71 | 1.23 |
| `examples/rotating_cube/rotating_cube.iron` | 34 | 22.5 | 0.96 | 1.35 | 1.13 |
| all 18 | | 267.0 | 16.79 | 26.99 | 15.38 |

What the numbers say:

- The pass is 6.3% of an unchecked `check` over the corpus, and about
  1 ms or less on every example.
- A cold cache costs more than no cache (the results are also written):
  1.6 times over the corpus.
- A warm cache pays only on the large program (6.35 ms to 3.76 ms on the
  standard-library fixture). On the examples it is no faster than
  analyzing again, because inferring the summaries, which every run does,
  and reading the table cost as much as the rules save. The cache is
  correct (I6) and not yet worth its I/O on small programs.

`test_borrow_cost` runs the script in the test suite with wide limits
(the uncached pass at most half of the unchecked check over the corpus,
and no single pass over 250 ms), so it fails on a rule that becomes
quadratic and not on a loaded machine.

## Nothing set changes nothing

With no flag, manifest key or hint the compiler must behave as it did
before the checker existed. `scripts/compare_compiler_output.sh OLD NEW
CORPUS OUT` runs two compiler builds over every `.iron` file under
`tests/` and `examples/` of a tree and compares the output and exit status
of `check`, and the C that `build --emit-c` writes for each file the old
compiler accepts. Against `main` at 4e8bf0f3, over `main`'s 2,291 files:

| | Files |
|---|---|
| accepted, C byte-identical | 1,705 |
| rejected, diagnostics byte-identical | 585 |
| different | 1 |

The one difference is `tests/integration/diagnostics/iron_hints.iron`,
whose `W0617` help text lists the known hints and so now names `borrow`,
`noborrow` and `summary`. The comparison was run twice: with both
compilers reading `main`'s standard library, and with each reading its
own, ignoring the path and line number of standard-library sites in the C
(`NORMALISE=1`). The second matters because the hints and comments added
to `src/stdlib` move later lines down, which changes the line a run-time
error in the library reports and nothing else: the diff of `src/stdlib`
against `main` is 39 added lines, every one a `//iron:` hint or a comment,
so no library function was rewritten and no benchmark can move.

## Not followed

The gaps, by rule; each is covered by a run-time check.

| Rule | Not followed |
|---|---|
| B1 | a pointer stored in a `Mutex` or `RWLock` through a guard's `set`, read back through another guard; pointers into `rc` objects, unless one local provably holds the only handle (`rc_candidate`, `rc_note_use` in `borrow_loans.c`); a pointer to a list element that a function without a body leaves in storage of its caller, unless its declared summary says `stale(a)`; what a closure does when it runs, unless it is written at the call or held by a `val` (and then only arena resets and restores, and the assignment of an interface variable), or when the callee hands it on before it is called; a pointer into a narrowed `var` after the `var` was assigned a value that is not null; a pointer to a captured `val` taken inside the lambda and kept in a local of the function around it; a captured `var` whose cell ends before the function does; a `drop` value in a field of another value destroyed after a local it points to |
| B2 | a handle in an element whose index is anything but `+`, `-`, `*` of integer literals and local bindings (`index_known` in `borrow_consume.c`), or a handle returned by a call; a lambda kept by a function value or by a callee without a body or a declared summary |
| B3 | an interface variable replaced during one of its methods by anything but a closure that the method runs; lists reached through a pointer stored in an object or through a function value whose body is not known |
| B4 | a lambda that stores its own parameter in a global, unless it is held by a `val` and called by that name |
| B7 | a second holder of the same `rc` handle other than a binding made from the first by name and never reassigned; a global written by a method that assigns a field of its receiver, reached through a call (`borrow_loans.c` records a write for `restructures(self)` and `x>self` only); a read through a callee whose summary says `globals(r)` without names; closures, interface values and generic values count as safe to share |
| reach | a type of a library stub of format 1: nothing states what its blocks reach, so strict reports any value that holds it (`collect_stub_blocks` in `borrow_reach.c`). In a format 2 stub the stamp of `drop` and `copy` is the join over the library's types the object holds in fields (`type_blocks` in `borrow_stub.c`), which over-counts. Inserted calls of types whose source is in the build are followed by type, which over-counts |

## The editor

The language server runs the same pass (in-memory cache, no disk). A
violation's second location is sent as `relatedInformation`
(`src/lsp/facade/diagnostics.c`), hover on a function shows its stamp, `(fully)` when it is fully verified,
and, when it is not the default, its summary (`src/lsp/facade/hover.c`, read
from the analysis through `IronLsp_CompileRequest.borrow_out`), the
`//iron:` completions include `borrow`, `noborrow` and `summary`, and
`E0374` has a quick fix that inserts `//iron:noborrow`
(`quickfix_borrow_raw.c`).
