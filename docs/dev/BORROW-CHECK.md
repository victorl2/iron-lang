# Borrow checking: invariants

What a `verified` stamp says about a function (manual 6.9), and which part
of the implementation keeps each part of it. The design, with the reasons
for what was left out, is `docs/plans/2026-12-05-borrow-checker-design.md`.

## The guarantee

A function stamped `verified` does not, in its own body, do any of the
following, as far as the flows listed under "Not followed" allow:

1. obtain raw memory or call C directly (B5, `E0374`);
2. use a binding after it was freed, consumed by a call, awaited or taken (B2, `E0375`);
3. use or return a value that borrows from storage that has ended, or
   leave one in storage of its caller (B1, `E0376`);
4. change a list, a map or a set, itself or through a function it calls,
   while it is iterated or one of its elements is held by a call, or change
   a place an earlier operand of the same operation was read from in place
   (B3, `E0377`);
5. store a value that borrows from a local in a global or a `shared` object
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
elements, payloads and `shared` and `weak` handles, not through a pointer:
see "A pointer runs no block of its pointee" below), anchored at the first
expression of that type. A new inserted call (an operator method, an iterator protocol) needs
an edge there. The report's foreign boundary is the set of bodiless
functions reached from the package, built-in functions included
(`Iron_BorrowResult.foreign`), and each function's own bodiless callees
(`Iron_BorrowFunc.foreign_calls`). One that takes or returns a pointer, a
view or a function on the default summary is marked `assumed`
(`is_assumed` in `borrow_reach.c`): report data only, it rejects nothing. The checker never
removes or weakens a run-time check: `POINTER-SAFETY.md` holds whatever a
stamp says. The one way a stamp can drop a check is `elide_checks` in a
release build, for rules marked eligible, and none is (see "Dropping
run-time checks" below).

An enforced function also warns on an element read from a private local
list known to be empty after `take()` or `clear()` (`W0619`). The join
retains emptiness only when every incoming path has it. A warning carries
one emptying operation as a related location, including on cache replay.
It leaves the verification stamp and violation count unchanged.

### Regressions found by reviewing the rules

At merge the acceptance corpus had no example of a callback ignored by
its callee during list iteration, or of two distinct lists bound by one
destructuring declaration. Both drew E0377. B3 now requires a call of
the formal parameter on a reachable path before carrying a loop borrow
into the callback. A call inside a zero-iteration loop cannot run it.
It identifies a local by declaration and binding name. The executable
near misses under `tests/integration/borrow_accept/review_*.iron` exercise
these boundaries alongside the rejecting fixtures.

At merge strict reachability omitted calls to instance methods of primitive
types. Method lookup now uses their resolved type name, including for the
fully verified report.

B5 originally stopped at object and enum boundaries. It follows resolved
field and payload types and cuts cycles when a type recurs on the current
path.

At merge B2 revisited singleton loops, forgot awaited list elements after
a read-only method, and skipped consumptions inside a spawned body. Flow
now distinguishes zero, one, and potentially repeated iterations. A worker
gets its own flow state, and observing a local list preserves its slots.
E0325 tracks a task place by its declaration and full field names.
Shadowing the list preserves changes to its index in the inner block.
A deferred await reads its handle at each exit of its block, after the
return expression on a return and before the next iteration on a continue.
An integer parameter passed by value observes the index. A `var` parameter
can reset it, including in a closure that captures the binding.

At merge, overwriting a pointer field left the old loan in the owner,
and reading a sibling could falsely transfer that loan. Direct field stores
now replace the field, and field reads use origins known for that field.
A nested field read stops at the first dereference. A direct setter can
replace a known field even when its new value borrows from no local.
Passing the local to that setter only writes the destination field. A list
extraction uses origins shared by all its possible elements.

When a direct setter takes the address of a narrowed, changeable variable,
B1 tracks the expired pointer in the destination field and in a local
`val` copied from it. A field read or method invocation through that pointer
is E0376. The fact must hold on every incoming path. Forward flow skips
branches, loop bodies and short-circuit operands excluded by a Boolean
literal, including one under `not`. An intervening call or
indirect assignment can replace the field through an alias. It preserves a
pointer already copied into an immutable binding.

At merge a helper that saved and restored an arena appeared to reset
the entire arena. Restore summaries now name the save point. A caller
ends only loans allocated after that known point. A mutable checkpoint
passed by value retains its age until code could replace it. Each loop turn
that declares a checkpoint creates a fresh point.

At merge B7 treated a deferred read as a read at registration, missed a
read to the left of an await in the same interpolation, and treated a
worker’s private channel as shared. B7 now follows expression evaluation
and scope exits and resolves the thread that owns a local channel. It also
counts mutation through a `var` argument as a write to the caller’s global.

For strong handles held directly in locals, B1 checks the set of holders
when a binding is replaced or its block ends. B7 takes the object identity
at spawn and checks it at the competing access. An alias report requires
a task access common to its exits. A conditional write or a callee summary
that only says a method may write cannot establish that fact.

B7 kept one bit per spawn for "its task may be running": set at the
spawn, cleared at the `await` of its handle. A spawn in a loop whose
`await` was skipped on one turn (`continue`) left that turn's task
running with no handle, and the next turn's `await` cleared the bit all
the same, so a use after it raced with the earlier task (#1198, found
while working on `detaches`). The window now also keeps a `lost` bit,
set when the spawn runs while the bit is still set; a lost task is never
ended by an `await`. A new binding of a captured `var` on the next turn
clears both, since the earlier task holds the old cell. For a handle that
reset was wrong whenever the new binding held the same object (#1263): `val
alias = cell` on each turn made the lost task and the overlapping spawn
vanish. `binding_renews` now clears the state only for a local whose
initializer is a new object (`fresh_value`: `shared T(...)`, constructors
and list literals of values with no handle, `iron_loan_rc_factory` calls)
and whose every use keeps the object to itself (`use_confined`: field
reads of handle-free values, method receivers and arguments that
`iron_loan_rc_local_call` accepts, null tests, the send being followed).
Loop variables, pattern bindings, parameters and copies keep the state.
`thread_await_earlier_turn*.iron` in `tests/compile_fail/borrow` hold
both shapes.

The same window never looked at the spawn itself reached again: two
tasks of one spawn in a loop that write a captured `var` or a `shared`
object they share ran at once, unchecked (#1199). When the spawn runs
while its window is still open and the task may write the binding (on
some path through its body), B7 now reports the spawn as the other
access. Tasks that only read may overlap. The fixtures are
`thread_spawn_loop_overlap*.iron`, and
`borrow_accept/thread_spawn_loop_readers.iron` the near misses.

The `await` of a task closed its window even when the task had started
another one and left it running (#1263): `await outer` orders the spawn
of `inner`, not its accesses. `task_unended` walks the task's body
(closures it calls included) and keeps the window open across the
`await`, and across the publication edge, when a nested spawn is not
surely awaited in the body it is written in (`iron_borrow_task_awaited`),
when a callee's summary `detaches`, when a function value whose body is
not in view is called, or when the task sends a `shared` or `weak` handle
on a channel. The accesses of a nested task now count as the task's own
when measuring the task (`window_closure`) and in the holder sets
(`borrow_rc.c`), so a child that writes through a second handle of the
object is matched as the task itself is. Fixtures:
`thread_loop_*.iron`, `thread_await_child*.iron`,
`thread_await_task_sends.iron`, `thread_publish_child.iron`, and
`borrow_accept/thread_loop_new_objects.iron` for the near misses. Two
correct shapes were then rejected (#1264): `leaves_visit` walked every
lambda in the task, so a closure that holds a spawn and is never called
kept the window open, and it counted every send of a handle, also one on
a channel the task declares and uses alone. A lambda held by a local
`val` that is used only as a callee (`lambda_only_called`) is now walked
only at its calls; any other lambda is still walked where it is written.
A send on a channel for which `channel_stays_local` holds is no handoff;
`decl_home`, which that test reads, is now filled for the whole function
before the first task is checked (it was filled during the walk, after
the task's await question had been asked). Fixtures:
`thread_await_child_lambda_passed.iron` and
`borrow_accept/thread_await_ends_task.iron`. A second
holder reached through a field, an element, a tuple part, a weak upgrade
or a channel receive was closed afterwards (#1268, below).

### A function the callee runs, by its summary (#1723)

B3 gives a lambda written as an argument, or a function named as one, the
holds in force around the call (a `for` loop that is running, an element
the call borrows) when the callee runs it during the call. It decided that
by walking the callee's body (`iron_borrow_param_only_called`: the
parameter is called there, or handed to a function that does the same, and
nothing else is done with it). Three holes came from the walk, each an
accepted program that stops at the trap of the list:

- *A function of a library stub.* Its body is empty, so no library
  function was ever taken to run what it is given:
  `for s in names { invoke(func() { clear_names() }) }` with `invoke` of a
  library was accepted. The stub states the fact (`//iron:summary calls(f)`).
- *A callee that calls the function and keeps it* (`f()` and `kept = f`):
  "nothing else is done with it" failed, and the lambda was read as one that
  runs at a time the rule does not follow. It runs during the call all the
  same.
- *An interface.* A callee that hands the function to a method of an
  interface (`r.run(f)`) had no `calls` in its summary, because the call
  order was inferred before the implementations were joined into the
  signature; and a call that is itself through an interface
  (`d.run(func() { ... })`) had no declaration with a body to walk.

The rule now reads one fact, the `calls` of the callee's summary
(`param_called`): the callee may call the parameter before it returns,
itself or through what it hands it to. It is inferred from the body by the
flow analysis (`borrow_callorder.c`), stated by a stub, and joined over the
implementations of an interface method; `borrow_infer.c` joins the
signatures inside the fixed point of the call order, so a caller of the
interface reads it. When B3's own resolution of the callee finds no
declaration with a body (an interface method, a method name that more than
one type has), the declaration the summary is read from is used, for that
fact alone: the lists such a callee iterates meanwhile are not known, and
the operand rule covers the arguments lent to it. A parameter that is kept
and not called, or never used, does not run during the call, as before.

`tests/integration/stub_runs.sh` has 25 consumers of a library, each with
the same verdict against the stub and against the source in the three
modes; given a compiler from before the change it builds the ones that
were accepted and requires the trap. `stub_changes_fuzz.py --loops`
(`stub_changes_fuzz_loops`) generates libraries whose functions call, hand
on, keep, call and keep, or ignore the function they are given, directly,
on one path, in a loop, through an interface, or in a method, and consumers
that call them in a loop over a list the function changes or does not: the
stub build, the source build and the verdict the generator works out are
the same for every function.

Not closed: a function value that one call keeps and a later call runs
(`keep(f)`, then `fire()` in the loop) changes what `f` changes, and
neither the source build nor the stub build knows what that is where it is
run (#1740; gap table, `for_kept_function_run_later`). Since #2135 the
loop variable read after such a call is E0377 when the loop is over a
global, as that fixture's is ("The variable of a `for` loop views its
element").

### A function value the code can see (#1763)

B3 and the thread rule read calls off the tree by the name at the call. A
call of a local that holds a function named nothing, so three kinds of
program passed, each with a value the function itself shows:

- *The loop's own function.* `val f = wipe`, or `val f = func() { wipe()
  }`, then `f()` or `apply(f)` in a `for` loop over the list `wipe`
  replaces. Also one function down: `indirect()` in the loop, with
  `indirect` doing `val f = wipe` and `f()`, or `apply(wipe)`. The effects
  of a function (`effects_of`) had nothing for a function it gives to a
  callee, named or not.
- *The callee that loops.* `each(f)` over a global with `val g = f` and
  `g(it)` in the loop, or `val g = func(it: Int) { f(it) }`: the summary
  had no `calls(f)`, so nothing given to `each` ran during the call, and
  the loops it runs meanwhile (`iron_borrow_param_iterated_during`,
  `global_loops_during`) did not see the call either. And `each(f)` in the
  caller with `val f = wipe`.
- *A task.* `val f = bump`, then `f()`, in a task; `run(bump)` in a task;
  and a task that calls a `val` of the function around it bound to `bump`
  or to a lambda that calls it. Only a call that names its function was
  read for the globals it touches.

**The fact.** `iron_borrow_function_value(e)` (`borrow_summary.c`) is the
function an expression holds when the function around it shows it: a
named function, a lambda written there, a parameter, or a local `val`
initialized with one of these or with another such `val`. A `val` is
bound once, has one initializer and is declared before every use, so the
binding is that function wherever it is named, in a loop, a branch, a
lambda or a task. Everything else is NULL and is followed as before, that
is not at all: a `var`, a global (a `val` too: the key of a function in
the result cache does not cover a global's initializer), a field, an
element, the result of a call, a destructured binding, a parameter of a
lambda.

**B3.** A call through a `val` bound to a named function is a call of it
(`direct_callee`, `target_of`), and a `val` bound to a parameter is the
parameter (`is_fparam`, in `iter_during_visit` and `global_loop_visit`). A
lambda bound to a `val` runs where the `val` is called and where it is
given to a callee whose summary calls that parameter: its body is read
again there, by the walk that is at the call, as the body of a lambda
written in that place is (`bound_lambdas_walk` for the effects and the
two loop facts, `run_bound` for the body under check, with the holds in
force and those the call gives: every hold stays, since a bound lambda
cannot capture a list or its owner, E0328, and a `shared` handle it
captured is the list the loop holds). Each walk keeps the lambdas it is
inside, so one is not entered from itself, and the (lambda, holds) pairs
it has already read, so a chain of `val`s each calling the one before
twice is read once per distinct state and not 2^n times. Where the lambda
is written it is still a lambda that runs at another time. A callee that
replaces an interface-typed global (`assigned_visit`) is found through a
`val` as well, and a named function given to a callee that runs it in a
loop over a `shared` list is checked against that list. The effects of a function
now include what a named function changes of a global or of a shared
list when the function gives it, by name or by a `val`, to a callee that
calls it (`named_function_effects`); every function named in a body is an
edge of the order the effects are computed in (`callees_visit`).

**Call order** (`borrow_callorder.c`). `calls(f)` and `then_uses` read
`val g = f` as `f` at a call and as an argument handed on
(`slot_of_function`), and a lambda bound to a `val` as part of the body
where it is called or handed to a callee that calls it
(`bound_lambdas_at`), as a lambda written at such a call already was.
`then_uses(i, x)` now also holds when the callback is called first and a
lambda that mentions `x` runs after it; before, only the lambda's own
calls were ordered, so `reset()` then `{ p.hp }` in the callee passed
for the lambda written at the call too.

**The thread rule.** A function a task names as a value is taken as
called by the task, which is what a summary does for the function that
names one (#1756): `run(bump)`, `val f = bump`. A name of a `val` of the
function around the task that is bound to a named function is that
function. One bound to a lambda written outside the task makes the
lambda's body the task's: its nodes are read for globals, calls, blocks
and writes as the task's own nodes are (`task_function_value`,
`bound_globals_visit`, `task_node_globals`). A lambda written in the task
is read where it is.

**The cache.** Nothing new is read from another function that the key did
not cover: a named function is a unit the key names, with its summary
(`calls`), its effects and the loops it runs a parameter in, and a `val`
and its lambda are in the tree of the function. `borrow_cache_stale.sh`
edits the function reached through the `val`, the callee's loop and the
function a task reaches, with the checked function untouched.

**Models.** `thread_fuzz.py --values` (a stream of its own, seed-stable
for the other writings) rewrites uses of the cell globals as a `val`
bound to a function or to a lambda that calls it, in the task or at the
start of `main`, called by its name or given to a function that calls
what it is given, and as the function given by name; the stored cases
`1763_*` pin the reduced programs. `prog_fuzz.py borrow` has the area
`values` (drawn only when `PF_BORROW_AREAS` names it;
`prog_fuzz_borrow_values` runs it): a global list, or a list in a field
of a global, changed under a loop through such a value, in the loop's
function, in one it calls, or by the function given to a callee that
runs it in its own loop through a `val`; near misses that must be
accepted change another list, run after the loop, or are only bound or
handed to a function that never calls them.

**Measured** (seeds 1-6000, both handle writings alike; accept, reject,
accepted with a race, rejected without one). Plain 1491 / 4509 / 0 / 1324,
closures 382 / 5599 / 0 / 1687 (19 neither), globals 118 / 5882 / 0 /
1637, blocks 132 / 5868 / 0 / 1623: the same before and after, no seed
changed. Values: before 248 / 5752 / 37 / 1544, after 116 / 5884 / 0 /
1639; 132 seeds changed, all from accepted to rejected, none the other
way. 37 of them race in the model; built with the compiler before the
change and ThreadSanitizer, 30 report the race within six runs (65, 1205,
1722, 2463, 3150, 3154 and 3548 did not in six). The other 95 have no
race in the model and are rejected by the rule as written, as the same
program with the function called by its name already was. `prog_fuzz.py
borrow` area `values`, seeds 1-300: before, the 155 programs that change
the list under the loop were all accepted and stop at the list's
run-time check; after, the 155 are rejected and the 145 near misses are
accepted and run.

Not closed, and the owner's to decide with #1740: in the loop rule, a
function value whose function the code that runs it cannot see. An
element of a list of functions (`fs[0](it)`), the result of a call
(`each(make())`), a `var`, a field, a global, and a parameter of a lambda
bound to a `val` (`val r = func(f: func() -> Void) { f() }`, then
`r(wipe)`): `for_function_from_list_element` and
`for_function_from_call_result` under `tests/integration/v4/regressions`
pin two of them, in `elide_parity_known.txt`. Each is accepted and stops
at the list's run-time check. The thread rule has its answer: the next
section.

### A function value a task cannot follow (#1763)

Decided on the issue (2026-12-14): a task may call a function value the
checker cannot follow only if its type is `threadsafe func`, the
requirement a function handed to foreign code already has (#1452).

**What is not followed.** `iron_borrow_unfollowed_value(e, owner)`: the
type of `e` is a function type without `threadsafe`, `e` is not read
from a field declared `threadsafe`, and `iron_borrow_function_value(e)`
is neither a named function, nor a lambda, nor a parameter of `owner`. A
name that is not a binding (a function of the program, a built-in one
such as `println` or `range`) is no value at all. For a task `owner` is
NULL: a task is checked where it is written, and what the function around
it was given is not in view there, so a parameter of that function is not
followed either, nor is a parameter of a lambda.

**Where it is run.** `iron_borrow_call_unfollowed(table, call, owner,
&what)`, one walk for the task and for the summary:

- the callee of the call is such a value: `f()`, `fs[0]()`, `make()()`,
  `h.on_tick()` (a field called as a method, through an optional, a
  handle or a pointer too);
- an argument is such a value and the callee's summary `calls` that
  parameter, or the callee has no body (a runtime stub, a stub of a
  library, a signature of an interface), which may call whatever function
  it is given;
- the callee is itself a value other than a lambda (a parameter, a
  `threadsafe func`) and an argument is a function value of a plain type
  that is neither a named function nor a lambda: the callee may run what
  it is given, and nothing says it does not. A parameter of `owner`
  counts here, since the summary has no `calls` for it.

**The task** (`check_unfollowed_call`, from `task_node_globals`, so the
body of a lambda bound before the task is read too): such a call is
`E0380`, at the value.

**One function down.** A summary has `calls-unfollowed`
(`Iron_BorrowSummary.unfollowed_call`, the label of the function that
makes the call) when the body makes such a call (`scan_call` in
`borrow_loans.c`, with the function as `owner`: its own parameters are
the caller's to answer for, through `calls`), or calls a function whose
summary has it, names one as a value (`fn_value_effects`), or runs a
`drop` or `copy` block that has it. It is joined over the implementors
of an interface method, printed in a stub, read back from one, and part
of the signature the result cache keys a caller on. A task that calls
such a function is `E0380` at the call (`check_callee_globals`), naming
the function that makes the call. A lambda in the body counts, as it
does for globals: a function that builds a lambda cannot be told from
one that runs it.

**The list methods.** `[T].map`, `filter`, `reduce` and `forEach` are
runtime stubs, and their declared summaries did not say that they call
the function they are given. A function that handed its parameter to one
(`func mapped(xs, f) { return xs.map(f) }`) therefore had no `calls(f)`,
and neither rule followed what a caller gave it. The four now declare
`calls(f)`. This also closes a case of the loop rule that the same
omission left open: `other.forEach(wipe)` in a loop over the list `wipe`
replaces was accepted and stopped at the list's run-time check, and is
`E0377` (`stdlib/list_method_calls_function`).

**A lock global that holds an object (#1318).** A function that uses
such a lock (`handle_lock` in its summary) counts, where it is called, as
a write under that lock of an object with no identity, so that a handle
to the same object held outside the lock is seen against it. Only a call
that named its function was read, on the first thread and in a task: the
same function called through a list element, a `val`, a `threadsafe
func`, given by name to a callee, or one function down, was accepted
while a task (or the first thread) wrote the object with no lock, and
raced (`thread_lock_handle_value_*`, six programs; found by the
`--unfollowed` writing, seeds 3807 and 4120). `call_uses_lock_global`
now answers for a call: its callee's summary has `handle_lock` or
`runs_unknown` (inferred as `handle_lock` is, and not in the text of a
summary: the function runs, itself or through what it calls, a function
value nothing in it shows the function of, of any type); it runs a function value that is such a function (a
named one behind a `val`, a lambda whose body makes such a call) or that
nothing shows the function of, whatever its type; or it is given such a
function. It is asked only in a program that has a lock global holding a
handle, so a program without one is checked as before. A `threadsafe
func` counts here because this rule needs no promise to be sound: it
only asks whether the call may be that function.

**What the rule rejects that is correct.** The rule is by type, so a
call of a plain function value in a task is rejected whatever the
function does:

- a task that calls a closure it made itself and keeps in a field (a
  counter over a `var`: the stored case `1763_task_calls_own_closure`).
  A closure that captures a `var` cannot be a `threadsafe func`, so such
  a task calls it through the `val` it binds the lambda to
  (`borrow_accept/thread_func_values`);
- a task that takes plain closures from a channel and runs them
  (`Channel[func(Int) -> Int]`): the channel's type becomes
  `Channel[threadsafe func(Int) -> Int]`.

**What it left open.** A `threadsafe func` was checked where the value is
made for what it captures (`E0840`), not for what it does: a named
function that writes a global without a lock could be stored where a
`threadsafe func` is declared, and a task (or foreign code) that called
it there was accepted and raced. The rule above moves every unfollowed
call onto that promise; the promise itself is closed by the section
"What a `threadsafe func` does" below (#2175).

**In the repository.** Three files that passed in every mode are
rejected by the rule and were converted: `borrow_accept/thread_func_values`
(seven calls of plain `func` fields in a task),
`conventional/accept/closures/task_callbacks` and
`v4/7.5-stdlib/type_args_closures` (a channel of plain closures run by a
task). The issue estimated about 90 from a prototype; that prototype
counted calls of built-in functions (`range`, `println`) as calls of
function values.

**Models.** `thread_fuzz.py --unfollowed` (a stream of its own) rewrites
uses of the cell globals as calls through an element of a list of
functions, a field, a global, the result of a call, a `var`, an argument
of a function that calls what it is given, a function that calls a
global holding the function, and the parameter of a lambda; the holder is
made at the start of `main` or is a global, so no task names the
function. Writes of a lock global under its guard become calls through a
list of `threadsafe func` (accepted) or of plain `func` (rejected). The
documented verdict (`_global_verdict`, `_hidden_verdict`) rejects a task
that makes such a call, and a task that calls the closure a value that
hides state holds, its own included. The stored cases `1763_unfollowed_*`
pin each form.

**Measured** (seeds 1-6000, both handle writings alike; accept, reject,
accepted with a race, rejected without one; before is the compiler at
378b9034 with this generator). Plain 1491 / 4509 / 0 / 1324, globals 118
/ 5882 / 0 / 1637, blocks and deep 132 / 5868 / 0 / 1623, values 116 /
5884 / 0 / 1639, objects 1208 / 4792 / 0 / 1062: the same before and
after, no seed changed. Closures: before 382 / 5599 / 0 / 1687 (19
neither), after 342 / 5639 / 0 / 1727; 40 seeds changed, all from
accepted to rejected, none with a race in the model: a task that calls
the closure of a value it made itself. Objects with closures: before 305
/ 5685 / 0 / 1424 (10 neither), after 274 / 5716 / 0 / 1455; 31 seeds,
the same kind. Takes (#1473): 1485 / 4515 / 0 / 1330 before and after;
with closures before 380 / 5601 / 0 / 1689 (19 neither), after 341 /
5640 / 0 / 1728, 39 seeds of the same kind. Unfollowed: before 259 / 5690 / 29 / 1516 (51 rejected
only for a list a task captured without being awaited in its block,
`E0328`), after 83 / 5917 / 0 / 1672; 176 seeds changed from accepted to
rejected, none the other way. 29 of them race in the model (25, 315,
557, 663, 733, 768, 779, 905, 1116, 1189, 1234, 1235, 1517, 1694, 1829,
2254, 2621, 2624, 3051, 3437, 3456, 3548, 3702, 4398, 4545, 4794, 5735,
5747, 5911); built with the compiler before the change and
ThreadSanitizer, 19 report the race within six runs (557, 733, 779,
1235, 1517, 1694, 3548, 4398, 4545 and 5747 did not in six). The other
147 have no race in the model and are rejected by the rule as written:
the task calls a plain function value, or a call through a value may use
a lock global that holds the object another thread uses.

### What a `threadsafe func` does (#2175)

Decided on the issue (2026-12-17, option 1, no new syntax): the promise
of `threadsafe func` covers what the function does. Where a named
function or a lambda is made one, it is held to what a task that calls
it is held to.

**Where a value is made.** The type checker lists every expression that
is given where a `threadsafe` function type is expected, or stored in a
field written `threadsafe` (`thread_store`, `check_field_value`:
`Iron_Program.thread_checks`), and `iron_thread_check_stores` judges its
captures (`E0840`, every mode). The thread rule reads the same list, so
the two cannot disagree about what a site is: an argument, a declared
`val` or `var`, an assignment, a field at construction and by
assignment, an element of a list literal and of `xs[i] = f`, the
argument of a method of a generic type (`Channel.send`, `Map.put`,
`Mutex(...)`), an enum payload, a tuple part, a `return`, the arm of a
value `match`. `promise_sites` keeps the listed values that lie in the
function's span and `promise_visit` finds the nodes themselves in its
tree (an instance of a generic function has the spans of its template),
so a function that makes no such value is not walked.

**What is read there** (`check_promise`). `iron_borrow_promised_function`
is the function the value is: what `iron_borrow_function_value` shows (a
named function, a lambda, a local `val` bound to one), and also what a
global `val` of a plain function type is bound to, itself or through
other such globals, because `E0840` accepts the promise on that
initializer (`iron_thread_unsafe_value` follows it). Without the last
part `val on_request = count_one` at the top level, then
`serve(on_request)`, was a way around the rule. A named function is
read through its summary by `check_callee_globals`, exactly as a call of
it by a task is: the globals it writes, those it reads that some
function writes, `main-thread`, `calls-unfollowed`. A lambda's body is
read by the walk that reads a lambda bound before a task
(`bound_globals_visit`), with the `drop` and `copy` blocks of what it
captures (`check_block_globals` on the lambda): they run on whatever
thread copies or ends the closure (`thread_promise_drop_block` races in
the block when a task that received the closure ends it). The value
stands where a task stands on the rule's stack of tasks (`in_promise`),
which is all the reports need to say "a `threadsafe func` may run on any
thread, and this one ..." instead of "task `w` ...". Anything else (a
parameter, a field, an element, the result of a call) has a type that
carries the promise, or `E0840` rejected it: it was checked where it was
made.

**What the rule rejects that is correct.** It is by the promise, not by
who runs the function: a function made a `threadsafe func` and only ever
called by the first thread (a library that calls back before it
returns) is rejected when it writes a plain global. It keeps the state
in an atomic, a `Mutex` or a channel, or is passed as a plain `func`
(`thread_promise_declared_val`, the stored case
`2175_first_thread_alone`).

**Where it applies.** Where the checker is on, as every borrow rule. A
function marked `//iron:noborrow` that makes the value is not read (the
wrappers around an `extern func` take the handler as a parameter, so
the site is their caller). The initializer of a global is a unit of its
own with no marker: it is read under `--borrow-check=on`, `strict` and
the package setting, and not when only functions carry `//iron:borrow`
(`thread_promise/reject_global_initializer`,
`reject_unmarked_maker`). `E0840` for captures stays in every mode.

**The cache.** A function that makes such a value now depends on which
globals the program writes, as a function that starts a task does
(`cur_has_task`), and on the function behind a global `val`: a named one
is named as a unit, and a lambda's body has no hash of its own, so that
function is checked every time. `borrow_cache_stale.sh` edits the
function that starts to write a global the promised function reads, the
initializer of the global `val` (to another function, and the body of
its lambda), and the parameter and the field that become `threadsafe`,
with `main` untouched. The first three were accepted from a warm cache
before the key covered them. That script kept no table at all until
now: its programs are below `IRON_BORROW_CACHE_MIN_FUNCS`, so every
"warm" run was a run without the cache. It now sets the variable to 0;
the cases already in it pass as they did.

**Models.** `thread_fuzz.py --promised` (a stream of its own, set for
the whole run as `--takes` is) rewrites uses of the cell globals as
uses through a `threadsafe func` made from the function that does it:
an element of a list, a field, a declared global, a declared `val`, a
`val` of no declared type, the function given by name and a lambda that
calls it. The thread that made the use makes the call, so the run and
the races are those of the `--globals` program of the seed. The
documented verdict (`_global_verdict`) rejects the program where the
function writes a cell global or reads one that is written, in a task
or not, and lets a task call one that reads a global nobody writes. The
stored cases `2175_*` pin each form, and
`1763_threadsafe_function_writes_global` is no longer a listed gap.

**In the repository.** Nothing that was accepted is rejected. A counter
at the rule, over the 5398 `.iron` files of `tests`, `examples`, `docs`
and `src/stdlib` with `--borrow-check=on` (the fixtures of this change
included), saw 164 values made a `threadsafe func`: 73 lambdas (3 in
the standard library), 49 named functions and 42 values whose type
already carried the promise (1 in the standard library). 21 of them are
rejected, one in each of the 21 fixtures added here. The comparison
with the compiler before the change (`compare_compiler_output.sh`, 5345
files of `tests` and `examples`, `check` in the three modes and the C of
every accepted file) differs on those fixtures only: 19 in the default
mode, 21 with the checker on, and no generated C changed. The issue
counted 70 such lambdas and named functions before the fixtures, none
of which wrote a global: the callbacks of the foreign-callback tests
and of the Wine stand-in send on a channel or use an atomic.

**Measured** (seeds 1-6000; accept, reject, accepted with a race,
rejected without one; before is the compiler at 20c02d9a with this
generator, and at 79b8d9e5 for the parallel `for` writing of #1830 and
for a second run of the promised one). The 23 writings that existed are
the same before and after, no seed changed: plain and handles 1491 / 4509 / 0 / 1324, closures 342
/ 5639 / 0 / 1727 (19 neither), globals 118 / 5882 / 0 / 1637, blocks
and deep 132 / 5868 / 0 / 1623, values 116 / 5884 / 0 / 1639, unfollowed
83 / 5917 / 0 / 1672, objects 1208 / 4792 / 0 / 1062, objects with
closures 274 / 5716 / 0 / 1455 (10 neither), takes 1485 / 4515 / 0 /
1330, takes with closures 341 / 5640 / 0 / 1728 (19 neither), places
1482 / 4518 / 0 / 1333, parallel 1920 / 4080 / 0 / 797. Promised, both handle writings alike: before 166
/ 5831 / 12 / 1599 (3 neither), after 44 / 5955 / 0 / 1710 (1 neither);
124 seeds changed, all to rejected, none the other way. 12 were accepted
with a race in the model (1714, 2507, 2857, 3115, 3251, 3456, 3724,
3859, 4250, 4545, 5672, 5780); built with the compiler before the change
and ThreadSanitizer, 9 report the race within six runs at `-O1`, 2857
and 4545 at `-O0` (their reader is `eat(g.v)`, which `-O1` removes), and
1714 (two tasks, the first never awaited, that both write) did not in
66 runs. 110 were accepted with no race in the model and are rejected
by the rule as written: the function is made a `threadsafe func` and no
second thread uses the global meanwhile. 2 (2193, 5910) were rejected
before for a list a task captured without being awaited (`E0328`, which
is not a thread rule) and now have a thread error as well. The verdict
of the model and the checker agree on every seed but 15 (`strict`, an
`E0379` the model does not predict, the same 15 before and after) and 1
(`E0328` alone).

### Second holders of unknown identity (#1268)

B7 identifies an object only through direct local strong handles
(`borrow_rc.c`) and by-name copies (`aliases_of`). When an access went
through anything else, a field (`b.c.v`), an element, a tuple part, a
weak upgrade, a received handle or a parameter, the identity was unknown
and the access was accepted. `check_holders` now runs one more window per
spawn. `holder_scan_visit` records each `x.f` in the task (nested tasks
and closures included) where `x` is a `shared T`, with whether it writes
(assignment target or method receiver) and, when `x` is not a binding from
outside the task, how it was reached (`holder_how`). In the window,
`window_node` matches the starter's `y.f`, `y.f = v` and `y.m()` on a
`shared T` with `holder_match`: one side writes, and either the task's
path is unknown, or the starter's is (`starter_how`: not a capture of the
task, not a local whose value is a new object or a copy of one). A task
path of unknown identity is let through against a starter local for which
`binding_renews` holds (a new object, kept to itself). Not recorded at
all: a capture for which `binding_renews` holds, a `val` of the task
whose new object it keeps or only sends on a channel
(`task_local_private`; check_send covers a use after the send). An
object taken from a lock guard was excluded too, which #1296 replaced
(below). A `var` counts as known
only when every value it is given is. The matching is by
the object's declaration, not by place, so it rejects correct programs
where the starter's object of the same type comes from a parameter, an
element or a field; manual 6.9.8 lists them. Measured before merging: no
`.iron` file under tests/, examples/, apps/ or the stdlib changes result.
Fixtures: `thread_holder_*.iron`, and
`borrow_accept/thread_holder_near_misses.iron`.

### Publication through an atomic flag (#1169)

B7 closed a task's window only at `await` (channels and locks it knew
only for what they carry: a value sent, a handle inside a `Mutex`), so a
task that wrote a `shared` object and then set an atomic flag was
rejected (`litmus_atomic.iron` was listed as an over-rejection). The
window of `shared_use` now takes one more edge: `publication` in
`borrow_threads.c` recognizes the shape of manual 6.9.8 (one local flag,
`get()` everywhere and a single `set(v)` of a literal in the task's
top-level statements, one task per flag, plain field accesses before the
store and no handle after it) and the flow engine's `loop_exit` callback
reports the edge where a `while` condition such as `flag.get() != v` is
false; there the window closes, unless a task of an earlier turn was lost.
Why it is sound: `set` and `get` are `__ATOMIC_SEQ_CST` (`iron_threads.c`);
the flag holds only its literal initial value and `v`, so a load of `v`
read the task's single store, which happens before it, and each access
of the task precedes that store in program order and none follows it.
The task's own handle is released after its store, but retain and
release are atomic read-modify-writes and the final release fences before
`drop` (`iron_rc.c`), so that release races with nothing:
`thread_atomic_publish_release.iron` copies, drops and reads the object
at once after each wait over 3,000 turns, and lets the task hold the last
handle, clean under the thread sanitizer. The near misses
(`thread_publish_*.iron` in `tests/compile_fail/borrow`) keep each
condition necessary. (The thread rule has had a reference model of its
own since #1211: "The reference model of the thread rule" below.) `litmus_atomic.iron` now checks the accepted shape under the
thread sanitizer too, and keeps the shape that stays out of reach (one
flag, a new value per turn) in a `//iron:noborrow` function.

Two ordered shapes were still rejected (#1264). A polling loop left by
`break` (`while true { if flag.get() { break } }`) never reached
`window_loop_exit`, which sees only the false edge of a `while`
condition. `window_scope_exit` now closes the window where the block of
an `if` is left when its condition being true shows the flag holds the
stored value (`sees_store`), or where the `else` block is left when the
condition being false shows it (`waits_for`); `Ctx.if_of` maps each block
to its `if`. Everything in that block runs after the load, so closing at
its exit is safe on every exit kind. And a channel used as the
completion signal: `publication` now also takes a top-level `send` of
the task on a channel (`channel_decl`: a local `val` made by
`Channel[T](n)`), with the same conditions as the flag (`FlagUses` with
`recv` as the only other use, one task per channel, `h.f` only before
the send, nothing in or after it that may reach the object, #1296);
`window_node` closes the window
after a `recv` on it. With one send in the whole function, the `recv`
that returns took that value, and the send happens before it (manual
7.5.2). Fixtures: `thread_publish_break_before_store.iron`,
`thread_signal_*.iron`, and
`borrow_accept/thread_signal_break_and_channel.iron`.

### Aliasing through aggregates, calls and locks (#1296)

Four racing programs passed B7 after #1268, #1263 and #1264, each through
an alias the rules did not look at:

- `publication` asked the task to name no captured `shared` or `weak`
  handle after its signal, but looked only at captures whose own type is
  a handle. A capture of an object holding the handle (`h.bump()` after
  `flag.set(true)` or `done.send(0)`) reached the object after the edge.
  `task_uses_visit` now rejects, from the signal on and anywhere in a
  closure, a nested task, a `defer` or a parallel `for` before it, every
  name of a binding whose type may reach a writable `shared` object
  (`may_reach_object`: `iron_thread_unsafe_type` with proof required,
  which also counts closures, interface values and generic values, plus
  `reach_types` for a lock that holds a handle). Bindings declared from
  the signal on are exempt; their values come from names the walk checks.
  A call to a named function stays allowed: a function reaches an object
  only through its arguments and globals, and globals are E0380's.
- `holder_scan_visit` recorded only `x.f`. A method called on a handle
  reached through a field (`b.c.bump()`), and a handle passed to a
  function, wrote the object unseen; the starter side already counted the
  receiver. Both sides now enumerate `call_accesses`: the object a
  `shared` receiver or argument shares (a write, with the path it was
  reached by), and every object a receiver or argument reaches through
  the handles it holds (`reach_types`: fields, elements, tuple parts,
  payloads and the objects behind handles, at any depth), which have no
  identity. This also closes a capture of an object that holds a handle,
  used by a method or a call with no signal at all (`h.bump()` in the task,
  `cell.v = 2` outside): `shared_use` follows only the binding `h`, and
  nothing recorded the `Cell`. Methods of lists, maps and sets, of sync
  types, intrinsics and built-in functions are left out: they move
  handles and write none of the objects. `object_of_type` no longer
  counts a handle to a frozen object or to a sync type. What a lock holds
  is not counted as reached by a call given the lock (or a value holding
  one): the callee is trusted to use it under the lock's guards, so that
  passing a mutex to a worker function (`litmus_mutex.iron`) stays
  accepted. That trust is checked in the callee since #1299: a handle
  taken from a guard cannot outlive the guard (below).
- `guard.get()` was excluded from the holder check on the task side and
  counted as a known object on the starter side, which holds only when no
  handle to the object exists outside the lock. `Mutex(cell)` with `cell`
  used again, a handle taken out of a temporary guard (`val x =
  m.lock().get()`, released at the end of the declaration) or kept past
  the guard, and a write through a read guard all raced unseen.
  `guard_lock` now gives an access the lock it is made under: the guard
  is `l.lock().get()` used in one expression, or a local `val` guard used
  only by `get()` and `set()` with the handle confined (`use_confined`) in
  a local `val`; `lock_place` requires `l` to be a `val`, a parameter or a
  chain of `val` fields of one. Such an access is of unknown identity
  ("a lock guard"), and `holder_match` lets two accesses under the same
  lock pass. Proving that no outside handle exists (the object made in
  the `Mutex(...)` argument, never handed out) would also need every
  `get()` of that lock confined and the lock never passed on; that is
  not done, so a guarded access conflicts with a non-guarded access of
  the same type unless the other side's local renews.

Measured before merging on every `.iron` file under tests/, examples/,
apps/ and the standard library (3,148 files): none changes result; before
lock contents were left out of `call_accesses`, `litmus_mutex.iron` was
the one program rejected. Fixtures:
`thread_signal_*_after_*.iron`, `thread_signal_copy_before_send.iron`,
`thread_holder_field_method.iron`, `thread_holder_field_argument.iron`,
`thread_holder_aggregate_method.iron`, `thread_holder_starter_*.iron`,
`thread_holder_capture_method.iron`, `thread_holder_guard_*.iron`,
`thread_holder_read_guard_write.iron`, and
`borrow_accept/thread_holder_locks_and_calls.iron`,
`borrow_accept/thread_holder_aggregate_near_miss.iron` and
`borrow_accept/thread_signal_after_safe.iron` for the near misses.

### Regressions found by the randomized differential test

The borrow area of `tests/fuzz/prog_fuzz.py` ("The randomized differential
test", below) found programs that stopped at a run-time pointer check
while every function was stamped `verified`:

- A callback handed on (`apply2(f)` doing `apply(f)`) had no `calls(f)`
  in the summary of the function that hands it on, and B3 counted only a
  lambda the callee calls itself. Call order now reads the summary of the
  callee a parameter is given to, callees first until the facts stop
  growing, and takes over what that callee uses after calling it; B3's
  only-called test follows the same relays to functions
  (`structural_for_lambda_relayed`).
  A callback handed on to a method (`r.run(f)`) is followed as well
  (`structural_for_lambda_method_relay`).
- A callee that runs the closure it is given inside a `for` loop over a
  list it is given (`each(xs, f)`) pins the list, and a closure that
  emptied it passed. Such a lambda now runs with the list held
  (`iron_borrow_param_iterated_during`, `structural_callee_for_callback`),
  and so does a list field of the receiver a method iterates
  (`o.each(f)` over `self.xs`, `structural_method_for_callback`).
- A named function given as a callback (`apply(wipe)`) was not followed
  at all; the global lists it changes are now checked against the holds
  of the call (`structural_for_named_callback`).
- An interface value replaced while one of its methods runs was followed
  for locals only; a global assigned by the closure the method runs is now
  reported too (`structural_global_interface_replaced`).
- `s.weak()` counted as a copy that may keep the object, so the proof that
  `s` held the only handle was lost. A weak handle is no holder now; a
  strong one made from it (`w.shared()`) is not counted either, which can
  only report more (`loan_rc_weak_taken`).
- A copy of the only `shared` handle into another local (`val s2 = s`)
  counted as an escape, so a pointer into the object stored in a global
  passed B4. Copies between locals are followed now: the object dies with
  the function unless one of them escapes (`loan_rc_copied_local_global`).
- A closure that captured a pointer into a `shared` object counted as a row
  for several pointers, which keeps no `shared` loans; calling it after the
  last handle was assigned passed (`loan_rc_closure_released`). A list of
  pointers still keeps none: a listed gap (`ptr_shared_in_list_released`).
- `E0325`, which B2 relies on for repeated awaits, took a lambda for code
  that runs later and did not look inside it: a task awaited in a lambda
  given to `maybe` and then by the function aborted at run time. The awaits
  and takes in a lambda of handles from outside it now count from where the
  lambda is written (`await_in_lambda_then_outside`).
- A spawn body is analyzed on its own. A task that read a holder whose
  loan had ended was not reported; each read of an outer local in the body
  is now a use at the spawn (`loan_task_reads_expired`).

The areas added for the whole language (`tests/fuzz/pf_borrow_areas.py`)
found five more:

- `Map` and `Set` methods had built-in summaries (`put` stores its value
  into the map, `get` returns what the map holds) that B1 never read: a
  pointer put into a map outlived its local unreported, also through a
  `var` parameter. B1 now reads them as it reads a callee's summary
  (`loan_map_value_expired`, `loan_map_var_param`; accepted:
  `map_value_live`). As for a list, removing the entry does not end the
  loan: see "B1, the other way".
- A tuple or an enum holding one pointer counted as an aggregate, which
  keeps no `shared` loans; a pointer into a `shared` object kept in one was
  read after the last handle was gone (`loan_rc_tuple_released`,
  `loan_rc_enum_released`; accepted: `rc_tuple_enum_live`).
- B7 counted a method call on a `shared` handle as no access of the object:
  a task that called `c.bump()` while its starter wrote through another
  handle (`val mine = c`), or the other way round, passed
  (`thread_rc_alias_method_task`, `thread_rc_alias_method_starter`;
  accepted: `thread_rc_alias_method`). A method is a read of the object; a
  certain write only when it changes a list, map or set receiver, since a
  method's own writes are a "may" fact.
- A callee that iterates the `shared [T]` list it is given (`for x in xs`
  reads `xs.items`) and runs a closure in the loop was not seen to iterate
  it, so a closure that emptied the list passed
  (`structural_callee_for_shared_list`, trap and accepted sibling).
- The same callee over a map or a set it is given was not followed at
  all: a closure that removed an entry passed. A `Set` has no run-time
  check for it, so the program read on silently
  (`structural_callee_for_map`, trap and accepted sibling).

## I1. Analysis and enforcement are separate

Every unit (function, method, test block, global initializer) is analyzed
on every build, whatever the settings. `borrow_config.c` resolves one
enforcement per unit (hint, object hint, command line, manifest, off).
Package test blocks and standalone test programs receive the same policy, and
`iron_borrow_violation_labeled` in `borrow.c` is the only place that turns
a violation into a diagnostic: it does so only for an enforced unit, and
otherwise records the first violation with the stamp. Binding indices follow
AST traversal order. Simultaneous failures on return through multiple `var`
parameters are visited in parameter order. A rule never looks at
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
| a view read after the block of its source ended (#2710): a `var` view of a block around it assigned in an `if`, a loop body, a `match` arm or a deferred statement | `E0369`, on every build, where the view was taken (`view_scope_exit` in `view_check.c`: when a block is left, every view value whose source is rooted at one of its bindings is marked as a change of the source marks it, and `read_view` reports the first read; the value a `return` carries is left to the rule for a returned view, which stays silent for a view this rule reported). The variable of a `for` loop and a binding of a `match` arm are names for a value elsewhere (`collect_name_take`, `name_value`): each has a slot that holds the places it may name (the elements of the list or of what the view looped over is a view of at that moment, the subject), and a view of a growable list reached through it (`r.items.view()`) is a view of those places, held as well against a change written through the name (`Fact.written`), when every step from the list looped over or the subject down to the source has a declared type that is a plain object or a growable list (`declared_path`, `binding_declared`: the types of the declarations, since a narrowed optional is still copied; the element type for a loop variable, the payload type in the enum's declaration for a binding of a top-level pattern that is not boxed). A view of anything else reached through it (the bytes of a String, an array of fixed size, a bounded vector, anything behind a value of enum, optional or interface type, a binding of a nested pattern, a `match` on another name: the compiled code may read a copy made for the round or the arm, in depth for those types), and every view taken through the variable of a loop over a temporary, a table or a list behind a handle, is rooted at the binding and ends with the round or the arm. Reading a name slot is no read of a view | `E0376` (`report_use` returns for a view whose loan ended at a scope); `E0377` for a change of the subject of a `match` under a view of its payload that `E0370` already reported at the statement (`view_emit_in` in `borrow_operands.c`) | `tests/integration/view_outlives_block` (`test_view_outlives_block`), `prog_fuzz_borrow_viewblock` (`area_viewblock`), `compile_fail/borrow/view_of_payload_subject_replaced` |
| a view kept in a field, a global or a `shared` object | `E0369`, on every build | `E0378` (`report_long` returns for a view and for an object with a view field) | `longlived_stored_view`, and every `E0369` fixture in `borrow_corpus.sh` |
| a view kept as the payload of an enum (#2615): the declaration of the enum, and a value of a generic enum whose type argument is a view | `E0369`, on every build (`check_enum_payloads` and `typepos_visit` in `view_check.c`) | `E0377` at the change of the list: the hold of a view (#2228) ends where the view is wrapped, so no rule followed it through the enum | `view_enum_shapes*` (`test_view_enum_positions`), `conventional/reject/enums/view_kept_in_enum` |
| a view inside a parameter or a result type of a lambda, a view a lambda returns with no single view, String or list parameter or not from that parameter (#2640) | `E0369`, on every build (`check_signature` and the per-lambda `result_source` of `check_flow` in `view_check.c`), as for a named function; a view the lambda borrows from the function around it (a lambda written as an argument may) starts the lambda's run with a value of its own (`seed_outside`), so that a `var` joining it with the parameter does not pass for the parameter; a lambda in the initializer of a global is a root of `iron_view_check` of its own, for `E0370` and the type positions too | `E0377`: a call through a function value names its result by its one view, String or list argument (`view_origin`), which only holds when every function behind a value keeps to the signature rule | `view_lambda_shapes*` (`test_view_lambda_positions`), `conventional/reject/closures/window_picker_returns_other_list`, `conventional/accept/closures/view_windows` |
| a pointer to a local sent on a channel, also when the channel is a global or outlives the local | `E0379` (B7) | `E0378`, `E0376` | `longlived_channel_send`, `thread_send_pointer`, `longlived_global_channel_send`, `longlived_channel_outlives_local` |
| a pointer to a local captured by a task that is not awaited | `E0379` (B7) | `E0378` | `longlived_unawaited_task`, `thread_capture_pointer` |
| a list given a second owner, a `nocopy` value captured or copied into a `shared` allocation | `E0328`, `E0286`, on every build | `E0378` | `borrow_corpus.sh`, `rc_nocopy_binding.iron`, `rc_nocopy_get.iron` |

The always-on view check also uses the forward flow engine. It reports
`E0370` at a source change when a subsequent read can still reach the
changed view, including through an alias, a loop back-edge or a deferred
body. Rebinding a view replaces only that binding’s value.

A change made through a view (#2403; `m[i] = v`, `m[i].f = v`,
`m.slice(a, b)[i].f = v`, `xs.view_mut()[i].f = v`, with `m` a `ViewMut`)
is a change of the place the view is a view of, one element step and the
fields of the target further down. What the view is a view of is read from
the flow where the change happens (`change_through_view`): the sources of
the values its binding may hold there, or the place the view expression is
taken of. It ends the views whose source is that place or lies under it
(`m[i].items.view()`, the bytes of `m[i].name`), and no view of the list
around it: the element is replaced where it sits, so the view the write
goes through, a slice of it and another view of the list stay good. Before,
`m[i] = v` was no change at all and `m[i].f = v` was a change of a place
rooted at the binding `m`, which no view of a part is rooted at; with `m` a
parameter, whose source is the parameter itself, it ended `m` (#2405). As
for a change that names the list, the index is not told apart (a view of a
part of `m[0]` minds a write to the same part of `m[1]`) and an array of
fixed size replaced where it sits ends a view of it.

A writable view given to a function is such a change too (#2436, the
choice of 2026-12-18): a `ViewMut` argument given for a `ViewMut`
parameter is a write of an element of what the view is a view of, whatever
the function does, as a list given to a `var` parameter is a change of the
list. `view_mut_arguments` reads the call and the signature only: the
parameter of every declaration the call may run (`callees_of`: a named
function, a method, the inits of a type, the signature of an interface
method), else the parameter type of the function value that is called; a
`View` parameter is lent the read-only form and is no write; with no
signature to read (a function kept in a field and called as a method) the
view is given. The change is one element step under the sources the view
has in the flow at the call (`add_view_given`, then `change_through_view`
as for a statement), so it ends the views of an element or of a part of
one and no view of the list around it. The methods of the language that
take a view (`copy_from`, `equals`, ...) read it. What this costs is the
function that is given a writable view and replaces nothing under a view
of a part that is read afterwards (`pass(m)[0].n = 5`, a function that
writes a number): the caller takes the view of the part again after the
call. The summary of the callee is not asked: it is a "may" fact and the
verdict of an error of every build would depend on the body of another
function. `test_view_given_matrix` (`tests/integration/
view_given_matrix.py`) holds the shapes: eleven ways to hold the writable
view by fourteen things it is given to by three views of a part, 462
breaks (main at 23c35224 accepted them all in a default build, and 429
read freed memory there; the other 33 are the `returns` column, which
writes a number) and 1,353 near misses. `prog_fuzz_borrow_viewwrite`
(`area_viewwrite`) writes the breaks and the near misses of both, the
statement and the call (`via`).

A view that came out of a call that was given the list or a view of it
(`Fact.part`: `first_items(gs)`, a `var` view parameter the callee
assigned) has the list as its source and may be a view of something under
any element. A change through a view, a statement or a call, ends it when
its source is the place changed or lies around it; before, only a change
that names the list did (`gs[0].items = ...` overlaps `gs`), and the same
write through `m` read freed memory (the `helper` part of the matrix and
of `area_viewwrite`). The values of the view the change goes through are
left alone, also when that view came out of a call (`set(back(m))`: the
view that is given stays good under its own give). Whether a result is
such a view is asked of the types (`iron_borrow_part_yields`), which says
yes for a function that returns a slice of its parameter when the element
type holds an interface value or reaches itself: #2851. With the checker
on, a change made by a callee under such a view is the hold of #2228
(`VIEW_OF_PART`; the matrix of #2547, "A view of something an element
owns, by how it is reached"); a default build accepts it (#2840).

A writable view of a part that is taken through a view variable
(`m[0].items.view_mut()`, written through in the statement or given to a
function) is a view of a place under what `m` is a view of:
`through_sources` follows the place to the view it goes through
(`place_through_view`) and adds the steps to each source that view has in
the flow. Before, the place was rooted at the binding `m`, which no view
of a part is rooted at, so `m[0].items.view_mut()[0] = x` and
`set(m[0].items.view_mut())` ended nothing (the rows `inner` and
`inner_var` of the matrix).

One error is reported for a view and a statement: `tail(m)[0] = x` gives
`m` and assigns through the result, `two(m, m)` gives it twice
(`through_told`).

Still not followed by the always-on check, as for any change a callee
makes (the `view_callee` row): two view parameters that the caller gives
one list (a view of a part taken through one, the write through the
other), and a method of an element that is given the view of its list
(`m[0].work(m)`: inside `work`, a view of a part of `self` and a write
through the parameter). With the checker on
those calls are the clash of "A view is held until it is last read"; a
default build accepts them. An operand that is no view (a String, a list
or an element given by value) and a later operand that writes through a
writable view is #2426.

The type checker does not let a write through a read-only `View` pass
(#2404): `arg_source_is_mutable` answers no for a path through an element
of one, whatever binding holds the view, and the assignment and the
mutating call report it as E0235 (`place_in_read_only_view`). Past a
`shared` or `weak` handle or a pointer in the path the write is of what the
handle names, and the handle's own rule decides.

The loan rule does not follow a channel as the holder of a pointer or a
view sent on it when the thread rule reports that send
(`iron_borrow_send_crosses_threads`). So a channel that is itself a global
(`longlived_global_channel_send`) and a channel that outlives the local
whose address it was sent (`longlived_channel_outlives_local`) are `E0379`
only, not also `E0378` or `E0376`. A channel that never leaves its thread
is not reported by B7 and is followed like any other holder.
Both rules answer whether a channel leaves its thread from the same table
of where each local is declared, so a channel declared in a `spawn` body, a
closure or a `parallel` loop body is local to that body
(`channel_task_local_outlives_local`, `channel_lambda_local_outlives_local`,
`channel_parallel_local_outlives_local`: `E0376`; `task_local_channels` in
`thread_near_misses.iron`: accepted; #1639).
The loan rule then treats such a channel as it does one declared in the
body of the function, which gives two more verdicts that were missing in a
task: a pointer to a local sent on a channel behind a `shared` handle is a
store in a `shared` object (`channel_in_task_shared_holds_local`: `E0378`),
and a channel destroyed after the local it still points to is `E0376` by
its `drop` (the known gap `channel_drop`, #1647). Bodies inside one
another and a pointer carried in an object are pinned by
`channel_in_nested_task_outlives_local` and
`borrow_accept/thread_channel_carries_pointer.iron`. The generated test's
`chanreach` area (`prog_fuzz_borrow_chanreach`, seeds of its own) draws all
of it: the channel declared in the function, a task, a closure, a parallel
`for` or one inside another, behind a handle or not, the pointer as it is
or in an object, and the channel given to another task, a closure or a
callee (`E0379`) or kept. Each program is one the rules reject or one they
accept, and the other verdict fails; only `channel_drop` is counted.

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
`//iron:summary`, which only the standard library and library stubs may
write (`iron_origin_may_declare_summary` in `hir/stdlib_origin.c` decides
by the registered origin of the declaration's file, so a user file named
like a stdlib one is still user code; E0382 elsewhere, #1132), or inferred
by `borrow_infer.c`. Three facts
beyond the flows are part of the summary's text as well, so they survive a
library stub: for a
parameter that holds a function, whether the body may call it and which
other parameters it may use afterwards (`calls(f: a b)`, read off the body
by `borrow_callorder.c` for any callback slot and the first 64 slots of later
uses, respecting literal short-circuit conditions). B1 visits a callback
that a known callee invokes after the arguments finish evaluating. Reading
a scalar value parameter afterwards uses the copy made before invocation.
A non-variable parameter of a type holding a `nocopy` object by value
borrows its caller's place. B1 follows that place through the call summary
as it does for a pointer argument. The other
two summary facts record
whether a self-guarding global is reached (`globals(guarded)`, read by the
`shared` rule: a place a second handle could be put) and whether a pointer to
a list element was left in a parameter's storage (`stale(a)`, recorded by
`settle_elements` and `report_long` in inference, applied by `apply_call`
as a "may" dangle of the argument's row). Two more are per parameter:
`writes(a)`, a field of what the parameter is rooted at may be assigned
(recorded at an assignment and handed up through calls by `own_writes`;
`iron_borrow_summary_writes_slot` reads it, so a method called on a global,
or a function given `global`, writes the global for B7), and `result>a`,
the result stands for the parameter (declared only: a lock guard and its
lock; `lent_from` in `borrow_loans.c` makes a store into the guard a store
into the lock, or into a global lock as B4). A local guard variable records the lock it holds at each store. Reassignment updates its identity and joining different locks forgets it. A captured or aliased guard variable has no such proof. `val g = m.lock()` and `g = m.lock()` do not read `m`: the
guard takes over a borrow of `m` that has ended (`inherit_lent`), and
only a later use of the guard is reported, so a guard that puts a live
pointer back first is accepted. A lock's and a guard's `drop` read
nothing stored through a guard (`type_has_drop`). A store by a call is added to
what the destination held, except under `replaces(a>b)`: read off a method
whose last statement on every path assigns a parameter to the only field
of the receiver that can hold a borrow, and which neither reads that field
nor mentions `self` as a whole before (`iron_borrow_replaces_infer`), or
declared (`MutexGuard.set`, `RWWriteGuard.set`). `apply_call` then replaces
the loans of a local named whole (`whole_local`), and of the lock a guard
stands for, and the receiver is not a use of what it held
(`classify_ident`), as with an assignment to the local. It is a fact of one
body, so it is not joined into an interface signature, and a summary
being inferred never drops a loan. Stub format 3 carries it with
`writes(a)` and `result>a`. A call resolves to a
function, a method of the receiver's type, the `init` of a constructed
type or, for a type of the runtime, its `new` stub (`Mutex(v)`), and for a
list to a method the library declares (`func [T].map`). A pointer passed
to a parameter of a generic type is the value itself: what the summary
says the value carries includes what the pointer points to. Built-in methods with
no declaration to carry a hint (`push`, `view()`, `bytes()`) are handled in
the rules themselves; `borrow_builtins.c` holds their summaries as a table
that no rule reads yet. A declaration of a library stub carries the stamp,
the summary and the list of changes its library's build wrote
(`borrow_stub.c`); no rule runs on it. That includes the private types a stub declares without `pub` because
its public declarations name them (#1430): an object among them has its
block stamps above it, since a consumer can hold a value of it. B3 is the exception to "summary only", and both of its readings of a
callee's body are part of the cache key: which lists the callee iterates
while it calls a function parameter (`iron_borrow_param_loops_hash`),
and which lists the callee changes, as paths from its parameters, receiver
and globals (`borrow_structural.c`). Whether the callee calls a function
parameter at all is not read from the body: it is the `calls` of its
summary (#1723, below).

Inference runs the same loan analysis as B1 with the parameters as
origins, callees before callers, recursion groups until nothing changes.
Summaries only grow during that fixed point, which is why it terminates.

A package that keeps `iron.borrow` (manual 6.9.17, `borrow_contract.c`)
gives each public function a second entry: its contract, read with the
same parser as a stub's `//iron:summary` (`iron_borrow_summary_parse`).
`iron_borrow_summary_of` returns the contract instead of the inferred
summary when the body being read, which `iron_borrow_summaries_set_caller`
names (the rules in `check_unit`, each pass of inference), is in another
package, or in another file with `contracts = "files"`. The facts a
summary's text cannot state (`integer_function`, the list operations, the
taken element, `incomplete`) are copied from the inferred summary when the
contract is read, so a contract never loses what the body proves. This is
sound because the contract is checked against the body after inference:
every item of the inferred summary must be in the contract, and every
`replaces(a>b)` of the contract in the inferred summary, since that item
lets a caller forget loans (`E0390` otherwise). The comparison is by item
text, which is canonical: both sides are printed by `summary_walk`. A
callee's cache key mixes its contract with its inferred summary
(`callee_sig`), so a stored result is right whichever one its caller
read.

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
hash is in the key of every function that starts a task). Passing a global
as a `var` argument in a task counts as a write to that global
(`thread_global_var_argument`). The names and
the touching function are part of the summary's signature in the cache
key.

A global of a library reached through its stub (#1721) has no declaration
in the consumer and no body that writes it, so `build_written` knows
nothing of it. An entry with no declaration is therefore taken as written:
a task that calls a function whose summary lists it as read is `E0380`
("which its library may write without a lock"). The library lists a global
as read only when it is a `var` or holds a function or an interface value,
so a `val` of plain data is never named. Two things keep the entry the
library's own. A name in a stub's summary is looked up among the standard
library and the stubs only (`read_named_globals`): a global the consumer
declares with that name is another variable, and taking it for the
library's gave the library's global the consumer's writers, and dropped it
altogether when the consumer's was a lock. And the two sets of a summary
are keyed by the name and by whether the entry has a declaration
(`add_global`), so a function that reads its own `counter` and calls into
a library that reads the library's `counter` keeps both; the text names
it once. The entry of a stub carries the stub's function as the one that
touches the global, for the report through a caller. Known over-rejection,
pinned in `tests/integration/stub_thread_globals.sh` (`unwritten-var`):
a `var` no function of the library writes is read by a task freely with
the library's source and rejected through its stub, which does not state
the fact (#1734). (A global that holds a plain function value was the
other one; since #1763 a task that calls it is rejected with the source
too, by its type.) `tests/fuzz/stub_thread_fuzz.py` generates a library
and a consumer of 12 tasks for each seed and requires, with the stub and
with the source, the verdict of its own model for each task; with
`--same-name` the consumer declares globals with the names of the
library's. At the time of the change seeds 1 to 3000 agreed (22,258 tasks
rejected with the stub and 13,742 accepted, 10,032 of the rejected ones
accepted with the source; with `--same-name` 21,163 and 14,837); with the
compiler before it 251 of the first 300 seeds had a task accepted that the
model rejects.

`main_thread` is the label of the function that must run on the main
thread, NULL for one that runs anywhere. A stub declares it
(`main-thread`), and a function takes it from a callee it calls outside a
closure or a spawn of its own: a lambda may be handed to the main thread,
and a task is reported where it is started. B7 reports a call by a task
to either, once per called function, and not a call in a lambda the task
only builds. The label is in the report, so it is in the summary's
signature. raylib's 265 window, input and drawing stubs carry it; the
audio play and callback registries are safe to use from tasks, and the text,
path, hash and code export bindings use per-call storage. The full
classification is in
[BORROW-STDLIB-STUBS.md](BORROW-STDLIB-STUBS.md#raylib-and-threads).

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
| `tests/integration/foreign_callbacks.sh` (`test_foreign_callbacks`) | functions handed to foreign code (#1452, #1981, #2001). B7 has no creation or join edge for a foreign thread, so the type checker requires `threadsafe` on every function type of an `extern func` parameter, written in it or held in a field or an enum payload of what it hands over, by value or behind a pointer or a handle (`E0841`, every mode) and the value is checked where it is made (`E0840`). An interface type handed over the same way must be a `threadsafe interface` or the type of a field written `threadsafe` (`E0841`), so the object behind the value is proved where it is declared or stored (`E0840`). The reject fixtures `tests/compile_fail/foreign_func_*.iron` give exactly the marked diagnostics in the three modes; `foreign_callbacks/accept_stream.iron` with its C stand-in (four foreign threads, re-entry from inside a callback, callbacks racing teardown, 25 open and close cycles) and `foreign_callbacks/accept_hooks.iron` with its own (handlers in the `threadsafe` fields of an object passed by value and behind a pointer, called on four foreign threads) and `foreign_callbacks/accept_listener.iron` with its own (a `threadsafe interface` value and an object whose field promises one, handed back to the program on four foreign threads) run plain and under the thread sanitizer with no report. Not covered: a function reaching C through a raw pointer write |
| `tests/integration/borrow_cache_corpus.sh` | I6 |
| `tests/integration/borrow_strict.sh` | `E0381`: one report per mistake, and none under `on` |
| `tests/integration/borrow_ratchet.sh` (`test_borrow_ratchet`) | reasons on vouches (`vouch_reasons = true` and `"issue"`, `E0393` under check and build, kept by `iron fmt`, listed by `--report-borrow` in text and JSON), the ratchet (`E0392` below the minimum, a note above it, `--update-ratchet` raising and never lowering, not under build), unneeded vouches under it (`E0394`), and `borrow_check = "changed"`: changed, committed, `--borrow-base`, untracked files, new-vouch notes, flags overriding it, bad revisions and no repository |
| `tests/integration/borrow_contracts.sh` (`test_borrow_contracts`) | `iron.borrow`: written sorted and deterministic, a widening is `E0390` at the function and not at the caller, the update moves it to the caller, narrowing, missing and extra contracts and another rules version make the file out of date (`E0391` under check, `W0625` under build), a vendored package's contract, a lower stamp, and the same stamps and summaries as the library's stub |
| `tests/integration/stub_private_types.sh` | the private types a stub declares (#1430): which, without `pub`, deterministic, `E0320` and `E0201` in a consumer as with the library's source vendored, and the drop stamp above a private object read under strict |
| `tests/integration/stub_changes.sh` | `//iron:changes` (#1635): what the stub states for each kind of change, and 31 consumers with the same verdict against the stub and against the library's source in default, `on` and `strict` mode; among them the instance of a generic library type that implements the library's interface or has a `drop` block, the copy of a default method, and the block of a private type behind an interface or a function value; a method only the library calls is read by `ironc check`; a stub without the lines, with one taken out, stated twice, unreadable or with an item cut short rejects; a verdict in the borrow cache does not outlive a block's line; `//iron:changes` in a program is `E0382` |
| `tests/integration/stub_runs.sh` | a library function that runs the function it is given (#1723): the `calls(f)` the stub states, and 25 consumers (a lambda or a named function that changes the list of a running loop, given to a library function that calls it, hands it on, calls it on one path, calls and keeps it, hands it to an interface, to a library method, to a function of the program that hands it to the library) with the same verdict against the stub and against the source in default, `on` and `strict` mode; kept and not called, never used, read only, after the loop, another list are accepted |
| `tests/compile_fail/borrow/structural_for_val_*`, `structural_callee_for_val_*`, `structural_callee_for_wrapped_parameter`, `structural_for_named_function_in_callee`, `thread_val_*`, `thread_named_function_argument`; `borrow_accept/review_function_value_near_misses`, `thread_function_value_near_misses` | a function value the code can see (#1763): the reduced programs of each shape, rejected in the three modes, and the near misses, which run to their end (the thread one under the thread sanitizer) |
| `tests/compile_fail/borrow/thread_promise_*` (19), `tests/integration/thread_promise/reject_*` (2), `tests/integration/thread_promise.sh` (`test_thread_promise`); `borrow_accept/thread_promise_near_misses`; `thread_fuzz.py --promised` | what a `threadsafe func` does (#2175): each place a named function or a lambda is made one, rejected with one `E0380` in the three modes (the two whose value is made in unmarked code: with the checker on), and the 17 of them that a second thread runs report a data race under the thread sanitizer when built with the rule off; the same places with functions that use an atomic, a `Mutex`, a channel or a global nobody writes, accepted and clean under the thread sanitizer; the generated programs against the model |
| `tests/compile_fail/borrow/thread_unfollowed_*` (15), `stdlib/list_method_calls_function`; `borrow_accept/thread_unfollowed_near_misses`; `thread_fuzz.py --unfollowed` | a function value a task cannot follow (#1763): each place such a value is read from and each way it is run, rejected in the three modes (each races under the thread sanitizer when built by the compiler before the rule); the same calls through `threadsafe func` values, and a plain value a task only hands on, accepted and clean under the thread sanitizer; the generated programs against the model |
| `thread_fuzz.py --values` (in the `thread_fuzz_*` parts), `prog_fuzz_borrow_values` | the generated programs of the same rule: uses of globals by tasks through function values against the model, and lists changed under a loop through one, with near misses that must be accepted |
| `prog_fuzz_borrow_ifacepay` | the generated programs of #2124: a pointer a method returns into the value of an interface place (a local, a field, an element, an object on the heap, a global, a `var` parameter), read after the place takes another value by an assignment, a callee, a function value, a method of an inline array or a later operand, with near misses that must be accepted; every program is built and run |
| `tests/fuzz/stub_changes_fuzz.py` (`stub_changes_fuzz`, `stub_changes_fuzz_far`) | generated libraries and consumers (#1635): each consumer function has the same verdict against the stub and against the library's source; `--far` adds, on a random stream of its own, generic implementors, default methods and blocks of private types; `--globals` (`stub_changes_fuzz_globals`, #1612) adds, on another stream, `pub` globals of the library that its functions change and consumer functions that hold a place under one as an operand (same verdict from both builds) or loop over one (the stub build may reject what the source build accepts, never the reverse) |
| `tests/integration/stub_globals.sh` | the globals of a library in a consumer of its stub (#1612): read, written, initialized before the program's and dropped after them, the same output as with the library's source; B3 and B7 over them with the verdict of the source build, and the one known over-rejection (a function that only writes an element of a list the consumer loops over) |
| `tests/integration/borrow_stub.sh` | a library built, its stub's stamps and summaries, and a consumer checked against them, strict included. `globals(guarded)` is read from a rewritten stub: a library build does not prepend the standard library (`emit_archive` in `src/cli/build.c`), so a library cannot hold a `Mutex` or an atomic itself and no built stub states that item yet |
| `tests/integration/borrow_corpus.sh` | the accepting fixtures under `strict`, then each program run with a 20-second timeout and its expected output when supplied |

## I5a. No result is not a clean result

A rule that stops before the end of a function (the flow engine's limit
of 256 passes over one loop, an
allocation that fails) has proved nothing. It sets
`Iron_BorrowFunc.incomplete`, or `Iron_BorrowSummary.incomplete` while a
summary is inferred; inference hands the latter to every caller and
through interface signatures. Such a function is `unverified` unless
vouched, is never stored in or read from the cache, and is not an error
(I5). `test_borrow_loans` holds both forms.

## I6. The cache changes nothing

A cached result is the list of a function's violations, keyed on
everything the rules read (`borrow_cache.c`; the inputs are listed in
`docs/compiler_architecture.md`). Replaying it goes through the same door
as I2, under the current enforcement. `tests/integration/
borrow_cache_corpus.sh` requires identical reports and diagnostics
uncached, cold and warm for every borrow fixture. A change to a rule, to
the summary format or to what a rule reads must bump
`IRON_BORROW_RULES_VERSION`.

A type hashed for a key is followed 256 levels deep, well past what any
rule follows; a program with a deeper one is not cached at all rather
than keyed on part of a type.

## Cost

The pass follows the size of the program, not its shape: the call graph
is walked with explicit stacks (cache keys, B3's effects), what the
members of a recursive group share in their keys is hashed once per
group, and `tests/integration/borrow_scale.sh` holds a chain of 100000
calls, a ring of 3000 functions and 20 nested loops to that.

`scripts/bench_borrow_check.py build/ironc --markdown` measures the pass
on a fixed corpus: the two standard-library fixtures (every module
imported) and every program under `examples/`. Times are milliseconds,
medians of 15 runs of `ironc check` with a release build on Linux x86-64
(24 cores, load average about 2 while it ran). The pass columns are the
CPU time of the borrow pass alone, summary inference included; "check" is
the wall time of the whole process. "Table" says whether the program is
large enough to keep stored results (below).

| Program | Functions | Table | Check, off | Pass, no cache | Pass, cold | Pass, warm |
|---|---|---|---|---|---|---|
| `borrow_stdlib/all_modules.iron` | 388 | yes | 36.3 | 5.82 | 6.87 | 3.49 |
| `borrow_stdlib/raylib.iron` | 34 | no | 15.6 | 0.53 | 0.54 | 0.53 |
| `examples/http_crud/client.iron` | 14 | no | 5.9 | 0.23 | 0.23 | 0.23 |
| `examples/http_crud/client_verify.iron` | 14 | no | 3.9 | 0.19 | 0.27 | 0.20 |
| `examples/http_crud/server.iron` | 32 | no | 7.6 | 0.43 | 0.43 | 0.44 |
| `examples/model_viewer/model_viewer.iron` | 34 | no | 16.0 | 0.65 | 0.65 | 0.65 |
| `examples/networking/file_operations.iron` | 5 | no | 2.9 | 0.21 | 0.21 | 0.21 |
| `examples/networking/http_keep_alive.iron` | 18 | no | 3.9 | 0.36 | 0.36 | 0.26 |
| `examples/networking/https_client.iron` | 17 | no | 3.4 | 0.27 | 0.31 | 0.32 |
| `examples/networking/https_server.iron` | 17 | no | 3.5 | 0.27 | 0.27 | 0.28 |
| `examples/networking/rest_server.iron` | 18 | no | 4.1 | 0.28 | 0.30 | 0.32 |
| `examples/networking/websocket_client.iron` | 17 | no | 4.0 | 0.26 | 0.32 | 0.34 |
| `examples/networking/websocket_echo_secure_server.iron` | 18 | no | 4.1 | 0.33 | 0.33 | 0.46 |
| `examples/networking/websocket_echo_server.iron` | 18 | no | 4.0 | 0.38 | 0.31 | 0.33 |
| `examples/pong/pong.iron` | 34 | no | 27.9 | 0.75 | 0.74 | 0.75 |
| `examples/post_fx/post_fx.iron` | 34 | no | 16.6 | 0.71 | 0.72 | 0.71 |
| `examples/raylib_showcase/raylib_showcase.iron` | 34 | no | 16.5 | 0.82 | 0.82 | 0.81 |
| `examples/rotating_cube/rotating_cube.iron` | 34 | no | 15.1 | 0.61 | 0.62 | 0.61 |
| all 18 | | | 191.4 | 13.09 | 14.30 | 10.94 |

What the numbers say:

- The pass is 6.8% of an unchecked `check` over the corpus, and under
  1 ms on every example.
- The stored results pay where they are used: 5.82 ms to 3.49 ms warm on
  the standard-library fixture, and 1.18 times the uncached pass on the
  first run, when the keys are made and the table is written.
- A program of fewer than 64 functions (`IRON_BORROW_CACHE_MIN_FUNCS`)
  keeps no table, so its three pass columns are the same run: every
  example is one.

Where the time of the large fixture goes, from the breakdown
`IRON_BORROW_TRACE=1` prints after the totals (milliseconds):

| | Summaries | Keys | Rules | Table read | Table write | Reach |
|---|---|---|---|---|---|---|
| no cache | 1.6 | 0 | 3.3 | 0 | 0 | 0.5 |
| cold | 1.6 | 0.8 | 3.4 | 0.02 | 0.13 | 0.4 |
| warm | 1.6 | 0.8 | 0.02 | 0.05 | 0 | 0.4 |

The stored results save the rules and nothing else: summaries are inferred
on every build, since the keys read them. A key costs about a quarter of
running the rules on its function, and opening, reading and writing the
file a fixed tenth of a millisecond. On `examples/pong/pong.iron` that was
0.17 ms of keys and 0.09 ms of writing against 0.17 ms of rules, so a
table made the first run slower and no later run faster; before the
threshold a cold cache cost 1.6 times no cache over this corpus. The
threshold is where the saving is clear of the fixed cost, and it applies
to the table on disk only: the language server's table has no file.

`perf_borrow_cost` runs the script with wide limits (the uncached pass at
most half of the unchecked check over the corpus, no single pass over
250 ms, the warm pass at most 1.25 times and the cold pass at most 1.75
times the uncached one), so it fails on a rule that becomes quadratic, or
on stored results that stop paying. Wide as they are, the limits are
times, and a loaded machine did fail them: it is a performance check run
by hand (`scripts/perf_manual.sh`, docs/dev/ci-gates.md), not a test of the
suite (#1825). In the suite `test_borrow_cost` runs the script once
without limits: every file is checked in each of the four ways and the
pass reports its time.

## The randomized differential test

The stamps are checked against the run-time pointer checks on generated
programs by the borrow area of the program fuzzer (`tests/fuzz/pf_borrow.py`,
driven by `tests/fuzz/prog_fuzz.py`). Each program is one scenario function
built from the shapes the rules reason about: a checked pointer carried into
a holder (an optional, a `Hub` through a method or a `var` parameter, a
`PtrBox`, a closure, a list of pointers, a global) past the end of what it
points to (a block, a frame, `free`, an arena reset or restore, the last
`shared` handle, a list element lent to a call), a list changed while a
`for` loop, a callee or a lent element holds it, freed and awaited values,
an arena receiver reset during its method, an interface variable replaced
during one of its methods, `Box` inside `//iron:noborrow`. Conditions are
calls the checker cannot see through, so either outcome happens at run
time. The source uses neither `&` nor `*var`.

Most programs come from the areas of `tests/fuzz/pf_borrow_areas.py`, which
cover the rest of the language: generic objects, interfaces, enums with
payloads, tuples, nested objects, maps, narrowed nullables, closures that are
kept, `var` parameters, recursion and call chains (`lang`); lists, `soa`
lists, `shared` lists, maps and sets changed during a loop or a callee's loop
(`iter2`); tasks, channels, locks, `threadsafe` and `shared` handles (`conc`);
loops with `break`, `continue` and early returns, and large functions
(`shapes`); views (`views`); `comptime` field loops (`comptime`); and the
declared summaries of raylib, `Mutex`, `RWLock` and `StringBuilder`
(`stdlib`). `PF_BORROW_AREAS=lang,conc` restricts a run to some of them.
The areas the issue asked for that are not generated are listed, with the
reason, in `NOT_GENERATED` there. A gap listed below that the generator can
hit is counted as `known_gap` under its name (`area_gap`, `KNOWN_REJECTS`),
also when it rejects a correct program (`store_adds`) or leaves a function
unfinished (`unfinished`).

Each program is checked with `ironc check --report-borrow=json` (stamps),
again with `--borrow-check` (the switch must reject exactly the programs
with an unverified function), then built and run. The outcome is one of:

| Outcome | Meaning |
|---|---|
| `disagree` | a pointer check fired and every function is `verified`: fails |
| `known_gap` | the same, from a shape listed under "Not followed" (`KNOWN_GAPS` in `pf_borrow.py`: a helper that takes a task handle out of the list it is given on one of its paths only, `task_call_cond`) |
| `agree` | a pointer check fired and a function is `unverified` |
| `site_verified` | as `agree`, but the check fired in a verified callee of the unverified function (kept under `site_verified/`) |
| `vouched` | the check fired in a `//iron:noborrow` function |
| `clean` | the run passed every check and every function is `verified` |
| `false_reject` | the run passed, a function is `unverified`, and the generator built the program with no path that breaks a rule: a possible false rejection (kept under `false_reject/`) |
| `reject_ran` | the run passed, a function is `unverified`, and some path breaks a rule (a condition that was false this time) |
| `rejected` | an older, always-on check rejects the program (`E0325`, `E0370`) |
| `missed` | every function is `verified`, the run passed, and the generator built the program to break a rule on every run where no run-time check looks (a data race, a pointer to a local left in a global, an image read after `unload()`, a set changed during its loop, a view read after its list changed): fails |
| `timeout` | the program ran past `PF_TIMEOUT` seconds (60) twice: fails |
| `switch`, `cfail`, `ironc_crash` | the switch disagrees with the stamps, the C does not compile, the compiler crashed: fail |

`ctest -R prog_fuzz_borrow` runs seeds 1 to 200 (about forty seconds with
four jobs on an idle machine). The long mode is the same command with other numbers:

    PF_BORROW_SEED=100000 PF_BORROW_COUNT=20000 \
        python3 tests/fuzz/prog_fuzz.py borrow build/ironc /tmp/bf 1 1 -j8 \
        --cached-runtime /tmp/bf_rt

A 90-minute run with eight jobs on the final rules (seeds 500000 to
555548, 2026-12-09) generated 55,549 programs: 52,499 compiled and ran,
18,976 with every function `verified` (392,915 of 430,774 functions).
Outcomes: 16,282 `clean`, 15,256 `agree`, 7,897 `site_verified`, 10,361
`reject_ran`, 1,969 `vouched`, 3,050 `rejected`, 724 `known_gap`
(`replace_gx` 449, `takeh` 193, a pointer in a list 43, a release under a
condition 31, in a closure 8), 0 `disagree`, 0 `false_reject`, 10
`timeout` (all ten pass when run again: the machine was busy).

A 65-minute run with eight jobs after the areas were added (seeds 600000
to 654917, 2026-12-09, all areas and families) generated 54,918 programs:
52,210 compiled and ran, 23,232 with every function `verified` (440,155 of
470,882 functions). By family: `lang` 10,047, `life` 8,322, `iter2` 6,546,
`iter` 4,962, `conc` 4,932, `shapes` 4,861, `views` 3,428, `comptime`
3,374, `stdlib` 3,366, `consume` 3,405, `pinned` 1,675. Outcomes: 20,694
`clean`, 7,742 `agree`, 8,641 `site_verified`, 11,959 `reject_ran`, 675
`vouched`, 2,708 `rejected`, 2,499 `known_gap` (`view_callee` 824,
`store_adds` 636, `narrow_setter` 257, `rc_aggregate` 174, `replace_gx`
154, `rc_list_field` 137, `consume_var_param` 119, a `shared` release in
`life` 91, `method_writes` 79, `iface_effects` 28), 0 `disagree`, 0
`missed`, 0 `false_reject`, 0 `timeout`.
That run used the rules before #1113. After it (`consumes(a)` inferred for a
`var` parameter, `releases(a)`, forwarded guard stores, `rc_list_use`), a
pass of 5,000 programs (seeds 700000 to 704999) compiled and ran 4,758,
2,131 with every function `verified` (40,259 of 43,034 functions):
1,921 `clean`, 706 `agree`, 744 `site_verified`, 1,110 `reject_ran`, 57
`vouched`, 242 `rejected`, 220 `known_gap` (`store_adds` 67, `view_callee`
62, `narrow_setter` 32, `rc_aggregate` 19, `replace_gx` 16, `rc_list_field`
10, `method_writes` 9, `iface_effects` 3, a `shared` release in `life` 2),
and nothing failing. An image unloaded through a `var` parameter helper,
119 `known_gap` before, is now reported (E0375).

Every result is appended to `OUTDIR/borrow_results.jsonl` with the choices
that shaped the program (`tags`), which group findings;
`prog_fuzz.py borrow IRONC OUTDIR SEED --reduce` (or `... SEED FILE --reduce`)
shrinks a disagreement to the lines it needs.

## Run-time checks as an oracle

The run-time checks of `POINTER-SAFETY.md` catch the mistakes the rules
rule out. A check that stops a run in code that is verified all the way
down is therefore a checker bug or a listed gap, and a rejection that never
stops a run under testing is a candidate false rejection. Both are
measured (#1124).

**The stamp table.** A build with the audit on carries one row per Iron
function with a body (file, first and last line, name, stamp, fully
verified), whether `main` and every global initializer are fully verified,
the same for each test of a test build, and a constructor that installs it
(`src/cli/borrow_audit.c`, appended to the generated C; the runtime side is
`iron_borrow_audit_note` in `iron_panic.c`). The audit is on for
`--borrow-audit` on `build` and `run`, for `IRON_BORROW_AUDIT=1` in the
environment, and for every test build (`iron test`, `ironc build --test`);
never with `--release`, for the web target or for a library archive. A table
in the binary was chosen over a side file because the panic itself has to
say it, in every runner and in user projects, with nothing to locate after
the process is gone. The table is read only when a check stops the program,
so a run that passes the checks is unchanged. A build without it gains
only the runtime's reporting function, which returns at once (the table of
`gap.iron` in `borrow_audit.sh` adds 136 bytes; its `--release` build
prints the panic it always printed).

**What a panic says.** These checks name the function of their source line
(the innermost function whose lines hold it; a lambda belongs to the
function it is written in) and its stamp: the dangling stack pointer (B1),
the stale heap pointer (B1 or B2), the stale arena pointer and the stale
save point (B1), the double free (B2), the receiver freed during its method
(B1), the pinned list and the replaced interface value (B3), and the task
handle claimed twice (B2, `E0325`). The pins, the save point and the task
handle have no source line and report the function as unknown. A check is
a checker bug (`borrow audit: rule ... broken in verified code`) when the
entry of the run is fully verified (`main` and the global initializers; in
a test build the test that runs, `iron_test_current`, set by the test main)
and the site is not in a vouched function. `iron_destructor_panic_rule`
carries the rule through the destructor divert. An index out of bounds, a
missing map key, `Box.unwrap()` on null (raw memory, only in vouched code)
and an interface parameter rebound to another implementor are not borrow
mistakes and say nothing more.

**The runners.** `tests/run_tests.sh`, `tests/integration/run_integration.sh`,
`tests/integration/run_iron_fixtures.py` (and so `borrow_corpus.sh`),
`tests/oracles/leak_check.sh` and `tests/oracles/opt_parity.sh` set
`IRON_BORROW_AUDIT=1` for their builds and fail a run whose output has
`borrow audit:` as a checker bug, before comparing its output. An
`@expect-panic` fixture is exempt: the trap corpus
(`borrow_corpora/traps.txt`) already pins what the checker says about each.
`iron test` fails such a test as before (it aborted) and counts it after the
totals. With every `@expect-panic` fixture under `tests/` and `examples/`
built with the audit (2026-12-10), no trap fixture stopped in code verified
all the way down; 88 named their function and stamp and 28 had no source
line. `test_borrow_audit` (`tests/integration/borrow_audit.sh`) holds the
messages, the JSON line, the per-test entry, a vouched site, an unverified
caller, and the plain and release builds without the table.

**In the randomized test.** `prog_fuzz.py borrow` builds every program with
the audit. A run the stamps call `agree` or `site_verified` (some package
function unverified) but whose own audit reports a checker bug has an
unverified function that `main` cannot reach: the check fired in verified
code all the same, and the outcome is `disagree`. A `disagree` the audit
does not report (a standard library function on the way that is not fully
verified, a check without a source line in vouched code) is counted as
`audit_mismatch` and not failed.

**Over-rejection.** For each rule, the programs that compiled and ran with
a function that the rule left unverified, and how many never stopped at a
run-time check. Those are split by what the generator knows: no path breaks
a rule (`false`: a false rejection, the `false_reject` outcome and the
`store_adds` known gap), a rule is broken on every run where no check looks
(`unseen`: a race, a pointer to a local left in a global; B4 and B7 have no
run-time check, so their rate says nothing about precision), or a path
breaks a rule that this run did not take (`untaken`: the conditions are
decided at run time). `run_borrow` prints the line `borrow: rejected
without a run-time stop, by rule`, writes `OUTDIR/borrow_summary.json`
(outcomes, known gaps by name, the metric) and, under GitHub Actions,
appends the table to the job summary.

A run of 6,000 programs with eight jobs (seeds 100000 to 105999, all areas
and families, 2026-12-10) compiled and ran 5,698: 2,286 `clean`, 840
`agree`, 909 `site_verified`, 1,352 `reject_ran`, 64 `vouched`, 302
`rejected`, 247 `known_gap` (`view_callee` 86, `store_adds` 58,
`replace_gx` 25, `narrow_setter` 25, `rc_aggregate` 24, `rc_list_field`
16, `method_writes` 8, `iface_effects` 4, a `shared` release under a
condition 1), 0 `disagree` and 0 `audit_mismatch`: outside the known
gaps, no run stopped in code verified all the way down, whether or not the
program had an unverified function elsewhere. Rejections that never
stopped at a check:

| Rule | Rejected and ran | Never stopped | No rule broken (`false`) | Broken unseen | Path not taken |
|---|---|---|---|---|---|
| B1 | 1,715 | 644 (37.6%) | 58 | 0 | 586 |
| B2 | 224 | 87 (38.8%) | 0 | 43 | 44 |
| B3 | 831 | 328 (39.5%) | 0 | 161 | 167 |
| B4 | 100 | 63 (63.0%) | 0 | 0 | 63 |
| B7 | 289 | 288 (99.7%) | 0 | 253 | 35 |

The 58 false rejections of B1 are all the listed `store_adds` gap (a store
by a call adds to what the destination held). The rest of each rate is
programs whose rule-breaking path depends on a condition decided at run
time, so a rate is an upper bound on over-rejection, not an estimate of
it; what matters over time is the `false` column and a rate that moves
without a rule change.

## The reference model

`tests/fuzz/borrow_model.py` states the rules of manual 6.9 a second time,
as a small abstract interpreter in Python, separate from the C
implementation (#1130). It covers what the `life`, `iter` and `consume`
families of `pf_borrow.py` generate: locals and blocks, `heap` and `free`,
arenas (reset, save, restore, the arena's block), checked pointers kept in
optionals, objects, lists, closures and a global, `shared` handles and
their copies, lists iterated by `for` or by a callee and elements lent to
a call that runs a callback, task handles, calls read through summaries,
and `//iron:noborrow`. For each function it computes the stamp, the
violations of the body as (line, code), and the summary in the syntax of
`--report-borrow`.

**The oracle.** `pf_borrow.classify` runs the model on every program of
those families and compares it with `ironc check --report-borrow=json`:
every stamp and every summary must be equal, and an unverified function's
reason must be one of the model's violations. `prog_fuzz.py borrow` counts
`agree`, `known` (only differences listed below), `outside` (a construct
the model states no rule for) and `disagree`; a `disagree` fails the run
like a disagreement with the run time, and the counts are in
`borrow_summary.json` and the job summary. `prog_fuzz_borrow` (seeds 1 to
200) runs it in every suite.

**The rules as the model states them.** A summary item is inferred as in
6.9.9; what is not obvious from the manual:

- A use of a holder is any read of it, including `q != null`, passing it,
  calling a method on it and `len()` of a list; a field that cannot hold a
  pointer, read from an object held by value, is not. The destination of a
  direct store (a function whose whole body is `a.f = b`) is written, not
  read, and when `f` is the only field of `a` that can hold a pointer the
  store replaces what `a` held; any other store by a call adds, unless the
  summary says `replaces`.
- `val c2 = c` of a `heap` value copies the value: `c2` is a local of its
  own.
- A pointer to a local, to a value `heap` gave a local, to an arena
  allocation or into a followed `shared` object, stored in a global, is
  `E0378`; a pointer to a lent element is `E0376` there. Stored in a `var`
  parameter by a callee, it is `E0376` at the call; left there by a method
  of the parameter itself (`h.set(c)`, `ps.push(...)`), it is `E0376` at
  the function's line when the function returns.
- An element of a list is lent to a pointer parameter, a `var` parameter
  and a parameter of a `nocopy` type; a plain parameter of an object type
  gets a copy. The list is pinned while the callee may run a callback and
  then use the parameter (`calls(f: p)`), or iterates it with `for`. The
  result of a call that carries a lent element is reported where it is
  used, or at once when it is passed straight to another call.
- A loop's state is joined with the state before it unless its count is a
  literal 1 (or 0). A `shared` handle that holds different objects on two
  joined paths, or that a closure of the function mentions anywhere, is no
  longer followed (6.9.12): its later release ends nothing. An object
  released on one of two joined paths stays ended, so what borrowed from it
  "may be used after" the release (6.9.5). The conditions of a path are
  not stated in the model: no generated program tests one twice. A
  handle that a closure mentions is not followed, unless every closure
  that mentions it is an argument of a function that calls it and keeps it
  nowhere: its body then runs at the call.
- A global handed to a `var` parameter counts as written. A named
  function passed as a value contributes its globals, shared list types
  and tasks to the summary of the function that passes it.
- `detaches`: a task handle is `running` from its spawn until an
  `await` of it in the same body (the function's, a lambda's or a task's)
  and `lost` when its spawn runs again while it may still be running.
  Either one at a way out (the end or a `return`), a spawn statement, a
  `var` handle, `take()` or any other use of the handle makes the
  function `detaches` (#1140). A handle taken out of a list the function
  was given is of a task its caller started: returning it does not.
- A function's summary lists, outside the text, the elements of a list
  parameter whose handle it ends on every way out (`takes`): the one
  must-set of the state, joined by intersection. An index is an integer
  literal or a value parameter. A later mention of the list, other than
  `len()`, drops its elements; a list that a closure mentions, or that is
  mentioned otherwise than as the argument of a call that takes from it,
  has none. At a call the argument must be a list named once in the call;
  the element is then awaited at the call's line, and it is one of the
  caller's own takes when the caller's list is a parameter.

**Known differences.** `KNOWN` in the model; each is set aside when it is
the only difference:

| Name | What the checker does | Where it is tracked |
|---|---|---|
| – | none: since rules version 113, a list that keeps a pointer into a `shared` object is followed when a weak handle was taken from it (`rc_list`), and its `len()` is a use after the release (`shared_len`), as after any other storage ended | #1110 |

**What it found.** Two summaries were incomplete and are fixed with this
model (rules version 95): a list of a global or behind a handle passed to a
function that restructures it (`grow(gxs)`) did not make the caller
`restructures-shared`, and a named function passed as a value
(`apply(mutate)`) did not bring its globals into the caller's summary, so
`scenario` could write `gxs` without saying so.

A run of 11,097 programs (seeds 200000 to 211096, 2026-12-10, with the
two fixes) compared 3,145 `life`, `iter` and `consume` programs that
compiled: 3,018 `agree`, 127 `known` (`spawn_detaches` 119, `shared_len`
5, `rc_list` 3), 0 `outside` and 0 `disagree`. The run time agreed as
well: no `disagree` and no `missed` among the 11,097.

`spawn_detaches` is gone since #1140: the checker and the model both
infer `detaches` only for a task that may still run at a way out (6.9.9).
Seeds 1 to 1,500 then gave 411 `agree`, 0 `known`, 0 `outside` and 0
`disagree`.

## The reference model of the thread rule

`tests/fuzz/thread_model.py` states the thread rule (B7, manual 6.9.8) a
second time, without reading `borrow_threads.c` (#1211). It makes two
statements about one program, which is a small tree that the generator
of `tests/fuzz/thread_fuzz.py` builds and that `render` writes as Iron.

**What the rule is for (`races`).** The tree is run as a set of threads.
Every access to an object or to a captured `var` is an event, and the
order between events is the happens-before relation of manual 7.5.2 and
nothing else: the order of one thread; a `spawn` before what its task
does; what a task did before the `await` of its handle returns; an atomic
store before the load that reads its value; a `send` before the `recv`
that takes its value. Two accesses to one place by two threads, one of
them a write, not ordered by that relation and not both made under one
lock (a read lock orders only against writers of the lock), are a data
race (7.5.3). Objects are the real ones of the run, so this statement
knows nothing of what the checker can or cannot follow. A program the
checker accepts must have no race.

**What the checker is documented to accept (`verdict`).** B7 for objects,
as the model states it:

1. *Tasks that may run.* A task may run from its `spawn` until an end the
   checker follows. An `await` of its `val` handle is one, unless the
   spawn was reached again while the task might run (the earlier task is
   lost) or the task leaves something running: a task it does not join,
   at any depth, a callee that `detaches`, a handle it sent on a channel
   another thread can reach. The atomic or channel signal of 6.9.8 is the
   other, in its one shape (a single store or send, a statement of the
   task's own body, one task per signal, only `h.f` on captured handles
   before it and nothing after), and only when every object the task
   reaches is published that way.
2. *Accesses.* An access has an object, which has an identity or none, a
   kind (read or write) and at most one lock.
   - Identity: a local strong handle, followed by name through copies
     (`val b = a`). One declaration is one object, and a new one on each
     turn of a loop only when its value is new and the binding is
     confined (only reached through; a `send` hands it over). Reached any
     other way (a field, a list element, a tuple part, a `weak` upgrade,
     a `recv`, what a guard's `get()` hands out, what a lock given to a
     call holds, what a value given to a call reaches beyond its own
     handle) the object has no identity.
   - Write: an assignment to a place the object holds (a field, a field
     of a part it holds by value, an element of a list it holds), such a
     place given to a `var` parameter, a method that is not `readonly` or
     `pure` called on such a part, a method that changes a list, a map or
     a set it holds (#2168); a call of a method that is not
     `readonly` or `pure`; a call or a constructor given the handle, or
     given a value that reaches the object; a `send` of the handle (the
     thread that takes it may write). Anything else that touches the
     object is a read. What may happen counts.
   - Lock: `l.lock().get()` in one expression, a named `val` guard with
     the handle kept in a local `val`, and a call given the lock `l`. A
     write through what a read guard hands out has no lock.
3. *Conflict.* Two accesses conflict when the threads that make them may
   run at the same time (the code being walked and a task that may run;
   two tasks that may run, the two tasks of one spawn in a loop
   included), they are of one type, one of them writes, they are not made
   under one lock, and they may be the same object: both identities are
   known and equal, or one of the two has none. A known object that only
   its own thread holds (a new object, never copied, stored or captured
   by another thread) conflicts with nothing that has no identity.
4. *The same binding.* Code that may run beside a task may not use a
   binding the task captured, whatever either does with it, when the
   binding's type reaches a `shared` object that can be written. This is
   coarser than 3 (two readers of one binding are rejected) and is what
   `shared_use` has always done; two tasks of one spawn hold the same
   bindings and are compared by 3 only.
5. *Hand-over.* After `ch.send(h)` on a channel another thread can reach,
   a thread that never ends may write the object: the sender may not use
   `h` again (4), nor reach the object any other way (3), and a task
   running at the send is in conflict with it unless the task's access
   is to a handle it received from that same channel.
6. *A callee that starts a task* with a handle it is given (`task(a)`) is
   rejected at the call when the object can be written: the task is not
   in view.
7. *Captured `var`s* are one cell per declaration, a new one per turn,
   compared by 3. A write is an assignment to it or to a part of it, a
   `var` argument, and a call on it or on a part of it of a method that is
   not `readonly` or `pure` (#1829). Only an `await` ends a task's use of
   a `var`: the signal of 1 hands back objects, and a `var` used before
   the store neither spoils that shape nor is ended by it.

**The oracle.** `thread_fuzz.py` runs both statements and `ironc check
--borrow-check` on each program:

| Result | Meaning | In `suite` |
|---|---|---|
| `ok` | accepted and race-free with `verdict` accepting, or rejected with a race or with `verdict` rejecting | |
| `MISSED` | accepted with a race, and `verdict` rejects: a hole | fails |
| `gap` | accepted with a race `verdict` accepts too: a gap the manual lists (6.9.12) | counted |
| `loose` | accepted and race-free in this run, but `verdict` rejects: the checker follows more than the manual says | fails |
| `strict` | rejected with no race where `verdict` accepts: the checker rejects more than the manual says | listed |
| `SPLIT` | with `--globals`: the program whose globals are declared by destructuring is not answered as the same program with one declaration for each global | fails |

The fixed seeds of every writing and the stored cases run in every suite
as the tests `thread_fuzz_0` (the stored cases) to `thread_fuzz_6`, each
a part of at most 2000 seeds of the table `SUITE` in `thread_fuzz.py`, so
that a part stays within its time limit on the sanitized macOS job
(#2452). A new group of seeds goes at the end of `SUITE`; when that needs
one more part, `thread_fuzz_parts` (in the quick subset) fails and names
the count to raise in `CMakeLists.txt`. The `threads` job of `fuzz.yml`
runs 40,000 new programs a night and
reduces what it finds. The generator's shapes: accesses beside one task
or two, tasks in loops with bindings declared again on each turn and
awaits that are skipped, tasks started by tasks (awaited, named or
bare), a callee that starts a task, aggregates that hold the handle (an
object, a `var` object, a list, a tuple, a `weak` handle), `Mutex` and
`RWLock` guards and functions given the lock, with and without a handle
kept outside the lock, atomic and channel signals followed by an access,
and handles sent on a channel to a task in view or to one a callee
started. With `--objects` the `var`s hold objects written through methods
(#1829, below). With `--places` the accesses of a cell are written one
step further in, through a `var` parameter or by a method of a part
(#2168, below). With `--parallel` a program also runs parallel `for`
loops, whose turns are two threads that run one body (#1830, below).

**Calibration.** The stored cases are the races of #1263, #1268 and
#1296, one program each. The model finds the race in every one, and each
compiler from before a fix accepts the cases that fix was for:

| Compiler | Stored cases accepted | Generated programs accepted with a race (of 6,000) |
|---|---|---|
| before #1278 (the fix of #1263) | the three of #1263, the five of #1268, three of #1296 (the two signal cases were rejected: signals were not followed yet) | 1,134: an aggregate holding the handle 461, what a lock holds 259, a handle sent on a channel 240, a method or a call on a handle 129, a loop, a lost or an unjoined task through the handle itself 37, a captured `var` 8 |
| before #1293 (the fix of #1268) | four of #1268 (the task that sends was fixed with #1263), the five of #1296 | 815: aggregate 360, lock 239, sent 141, method or call 71, direct 4 |
| before #1311 (the fix of #1296) | the five of #1296 | 613: aggregate 239, lock 214, sent 87, method or call 69, direct 4 |
| main with #1311 and #1316 | none of those; the nine `1211_*` cases | 331 with this generator (268 before it had the hidden receiver): lock 123, aggregate 74, sent 69, method or call 61, direct 4 |
| with the fixes of #1211 | none | 0 |

So the oracle finds the seven races of #1263 and #1296 and the container
holes of #1268 from generated programs alone, on the compiler that had
each, and the class counts fall with each fix. The stored cases keep
them found. The one case every one of these compilers accepts, `1299_guard_released`,
was a documented gap when the table was made (46 of 6,000 generated
programs, counted as `gap`). The guard rule (#1299, below) closes it, and
`verdict` now rejects it.

**What it found on main** (after #1311 and #1316; rules version 108 has
the fixes). 331 of 6,000 generated programs were accepted with a race.
Reduced, they were these holes, each now a stored case (`1211_*`) and a
fixture:

| Hole | Example | Fix |
|---|---|---|
| A second task started in the window was not code around the first unless it captured the same binding: a second binding of the object, or an object reached with no identity, raced unseen | `spawn { cell.v = 7 }` and `spawn { alias.v = 8 }`; `spawn { list[0].v = 7 }` and `spawn { cell.peek() }` | `window_closure` compares the captures of the other task by object (`window_alias`) and walks its body in the holder window (`body_access`) |
| What a method or a callee may write counted as a read for a known handle: two turns of a loop, or the starter through a copy, raced with it | `for … { val again = cell; spawn { again.bump() } }`; `spawn { alias.peek() }` then `cell.bump()` | `task_may_write` and the alias path count `call_accesses`; a `readonly` or `pure` receiver is a read |
| A second local was compared with the capture only when the allocation was certain and the task wrote on every path | `Holder(cell)` earlier made the identity uncertain; `if c { worker.x = 8 }` beside `mine.x` | `iron_rc_may_same`: the two may hold one allocation, and names copied from one another |
| Two turns of one spawn were never compared for objects without an identity | `for … { spawn { holder.c.bump() } }` | the holder window compares the task's uses with themselves when the spawn is reached again |
| A function given a lock reached nothing | `spawn { locked(m) }` beside `cell.v` with `val m = Mutex(cell)` | `value_accesses`: a write of what the lock holds, under that lock, with no identity |
| A sent handle was only followed by its binding | `ch.send(cell)` then `holder.c.v`; `ch.send(holder.c)`; a task that sends, awaited, then `holder.c.v` | `check_sent_holders`; the task's holder scan and `task_may_write` count a send as a write |

Two programs B7 used to accept on purpose are now rejected, because a
write that may happen is a write (`disjoint_task_paths` and
`conditional_method` of `rc_local_handles.iron`, now
`thread_alias_may_write.iron` and `thread_alias_method_write.iron`).
Three things the model showed to be stricter than the rule were relaxed:
a new object captured by a task and by the tasks that task starts is
still its own (`confine_visit`), a capture another task keeps to itself
is not what the first reaches through a field (`runner`), and the
holder window closes at a signal when everything the task reaches is
published by it.

Measured on every `.iron` file under tests/, examples/, apps/ and the
standard library (3,201 files, `ironc check --borrow-check`, main against
the branch): one program that is not a fixture changes result,
`apps/inventory/stub/src/main.iron`. Its request tasks all call
`serve_one(st, …)` with one `shared StubState`, which they write under a
global `Mutex(0)` taken by convention; the object is not in the lock, so
nothing the checker sees orders the writes (manual 6.9.12 now lists the
shape). The stub is not built with the borrow checker. After the fixes
6,000 generated programs give 5,954 `ok`, 46 `gap`, and no `MISSED`,
`loose` or `strict`.

### A handle taken from a guard ends before the guard (#1299)

B7 counts an access as made under a lock when it goes through what a
guard's `get()` hands out while the guard is held, and it counts a
function that is given a lock as using what the lock holds under the
lock's guards. Both rest on one local fact, which `guard_scan_visit`
(borrow_threads.c) checks in every checked function, whether or not it
starts a task: a `shared` or `weak` handle obtained from `guard.get()`
does not outlive the guard.

| Use of `g.get()` whose type holds a handle | Result |
|---|---|
| used in place: `g.get().f`, `l.lock().get().f = x`, a method on it, an argument of a call that does not keep it (`use_confined`) | accepted: a temporary guard lives to the end of the full expression |
| `val x = g.get()`, `g` a local `val` guard or a guard parameter, `x` confined (`Confine`: only reached through) | accepted: `x` is declared inside `g`'s scope |
| `val x = l.lock().get()` | `E0379`: the guard ends with the declaration |
| `x` copied to another binding, stored in a field, an element or a `var`, returned, captured by a closure or a task, sent, passed to a callee that keeps it | `E0379` |
| any other position: assigned, returned, sent, pushed, destructured, a `var` | `E0379` |
| a write through it when the guard is an `RWReadGuard` (field assignment, a method that is not `readonly` or `pure`, a call that may write it) | `E0379` |
| the type holds no handle (`Int`, `String`, an object by value) | not looked at: it is a copy |

"Holds a handle" is `reach_types`: a `shared` or `weak` handle to an
object that can be written, at any depth, through fields, elements, tuple
and enum parts. A pointer in a lock is B1's and B4's subject, not this
rule's. `guard.set(h)` is not restricted here: a handle put into a lock
while a copy stays outside is the unknown-identity case of B7.

Measured over the 3,203 `.iron` files of tests/, examples/, apps/ and the
standard library: no program changes result except the fixtures written
for the rule and three of #1311's (`thread_holder_guard_temporary`,
`thread_holder_guard_kept`, `thread_holder_read_guard_write`), which were
already rejected by B7 and now also get this report.

Two rules outside the checker keep this local view complete (#1342,
#1343, `guard_rules.c`, on every build). A guard is held only by a local,
a parameter or a temporary (`E0386`): a guard in a field, an element, a
tuple, an optional or a global, or a returned one, had no place where its
lock was released (the lock stayed taken for good), and `guard_lock` and
the summary of `lock()` already assumed no guard is stored. And a lock is
not taken while the same code holds a guard of it (`E0387`): a named guard
in scope, or a second unnamed guard in one full expression, which waited
forever. The oracle counts `E0387` as a rejection and the model has the
form `relock` (two unnamed guards of one lock in one expression), which
`verdict` rejects wherever it occurs.

The model has the two rejected shapes as access forms: `slip` (a callee
that binds a handle from a temporary guard and writes through it) and a
write through `rguard`; `verdict` rejects both wherever they occur.

### After the third review (#1318)

The eight programs of #1318 were run, and each is a stored case of the
oracle or a fixture.

| Item | On main before | Now | Fixture or case |
|---|---|---|---|
| 1 an interface value hides what it reaches | accepted race | `E0379`: `reach_types_in` follows an interface value to what the fields of its implementors reach, and a function value to what the captures of the program's lambdas of that signature reach (the hidden-reach table; the cache keys every function with a task or a send on `iron_borrow_hidden_reach_hash`) | `1318_interface_call`, `thread_interface_call`, `thread_closure_call` |
| 2 a callee keeps a handle past a temporary guard | accepted race | the guard rule above (#1299) | `guard_handle_temporary` |
| 3 a function using a lock global, after a signal | accepted race | `E0379`: the summary fact `handle_lock` (inferred, not written in hints) marks a function that uses a global lock holding a handle; such a call is an access under that lock and ends the signal's exemption of named functions. The same without a signal, and a lock in a field of a call's argument, were accepted too | `thread_lock_global_callee`, `thread_lock_global_after_signal`, `thread_lock_field_call` |
| 4, 5 a `readonly` method or a reading function counted as a write | false rejection | accepted: `iron_borrow_param_only_read` (a fact of the callee's body, in the callers' cache key) | `1318_readers`, `thread_readers`, `thread_reader_and_writer_call` |
| 6 methods on two distinct aggregates | false rejection | accepted since #1324 (private objects, below) | `1318_distinct_holders` |
| 7 same lock, object reached through an aggregate in the lock | rejected by the capture rule first: a `Mutex[Holder]` whose `Holder` has a `shared` field does not cross threads | accepted since #1324 (deep locks, below) | `1324_lock_holds_holder` |
| 8 an unrelated object written after the signal | false rejection | accepted since #1324 (below) | `1318_signal_then_other_object` |

Cost over the 3,220 `.iron` files of tests/, examples/, apps/ and the
standard library, and 6,000 generated programs: no program changes result
besides the fixtures above. Treating every closure and generic value as
reaching any object with a `var` field was measured too and rejects one
correct program (`type_args_closures.iron`), so closures are followed by
signature instead. Generic parameters were listed as a gap here; they are
not one (#1323, below).

### Generic values (#1323)

A generic function or method is borrow-checked once per instantiation,
on the monomorph, where a value of a type parameter has the concrete type
it was given: `reach_types_in` and the hidden-reach table see an
interface value, an object or a function value there as anywhere else.
The template itself is never run, so nothing is missed by not checking it
with `T` unresolved. `thread_generic_task_value.iron` (a generic function
with `T` an interface) and `thread_generic_object_method.iron` (a method
of a generic object) are rejected inside the generic body; a `task(T)`
fact still reports at the call when the argument cannot cross threads.
No rule changed; the manual and the comments in borrow_threads.c that
called this a gap were wrong.

### Handles to synchronization objects (#1405)

`handle_is_frozen` (thread_safety.c) asked whether the object behind a
`shared` or `weak` handle could be written, and answered yes for anything
with an element type: a `shared Channel[Job]` or a `shared Mutex[T]`
captured by a task was `E0379`, though the manual says these types are
shared freely. Methods through such handles only type-checked since #1400,
so nothing had exercised the thread rule through them.

**The rule.** A handle to a lock, a channel, an atomic, an arena or a
pool (`iron_sync_handle_target`; a guard and a task are left out, they
belong to one thread) is the object under one more name. `part_of` judges
it as it judges the object: `shared Channel[T]` and the atomics are
sendable, `shared Mutex[T]` and `shared RWLock[T]` when `T` is sendable
under a lock (`in_lock`: handles allowed, pointers and views not). The
same answer holds for a field (`frozen` already let a sync field
through), for the `ThreadSafe` bound, for a field of a `threadsafe
object` (#1403: `shared Mutex[Int]` was `E0840`,
`thread_threadsafe_shared_lock_field.iron`) and for a `task(parameter)`
fact (#1407: a `shared Channel[Job]` given to a function that starts a
task, `thread_shared_channel_given.iron`).

**What had to see through the handle** (borrow_threads.c, guard_rules.c),
each found by a probe or by the model:

- `is_named_object` strips a handle to a sync object, so every site that
  recognises `l.lock()`, `ch.send(x)`, `ch.recv()`, a lock given to a call
  and a lock global does so through the handle. `global_is_guarded` and
  `call_accesses` do the same for `iron_sync_type`. Before this a global
  `val M = shared Mutex(cell)` was not a lock global, and a function using
  it beside an outer handle to `cell` was accepted with a race
  (`shared_lock_global_twin.iron`).
- `reach_types_in` goes on into a lock behind a handle: the handle is
  sendable, what the lock holds is still reached.
- `lock_place` (both files) names a lock through a `val` handle and
  follows `val l2 = l` to `l`, so the two guards order each other
  (`thread_shared_sync_handles.iron`) and `E0387` sees the second `lock()`
  (`lock_twice_shared.iron`, `lock_twice_shared_copy.iron`).
- `only_read_at` no longer calls a function "read only" through a
  `shared Mutex[...]` parameter: `m.lock()` is not a field write, and what
  the guard hands out the function may write. The model found this one
  (case `1211_lock_call_twin` in its second writing: accepted with a race).
- `channel_stays_local` asks, for a handle, that it be a local `val` made
  with the channel (`shared Channel[T](n)`), and `channel_scan_visit`
  counts `ch.weak()` as a copy. A copy of a handle a task holds is that
  task's channel (`shared_channel_copy_sent.iron`,
  `shared_channel_weak_sent.iron`).
- `flag_decl` and `channel_decl` take the signal made behind a handle
  (`shared AtomicBool.new(false)`, `shared Channel[Int](4)`), so the
  publication shapes of 6.9.8 are the same in both writings.

**A lock per turn** (`lock_same_each_turn`). Two tasks of one spawn in a
loop were taken as ordered when both used guards of one lock place. A
place whose root is declared in a loop or a closure around the spawn, or
in the task, is another lock on each turn: `val m = Mutex(c)` in the loop
with a bare `spawn` under it was accepted with a race, with or without a
handle (`lock_each_turn.iron`, `shared_lock_each_turn.iron`, stored case
`1405_lock_each_turn`). The model now keys a lock by its declaration and
the turn it was reached in.

**The model.** Every program has a second writing (`Prog.handles`,
`thread_fuzz.py --handles`): each lock, channel and flag is made behind a
`shared` handle and helpers take the handle. `races` and `verdict` read
the tree as before, so both writings must get the same answers. `suite`
and `cases` run both. Seeds 1 to 6,000, on main before and with the
change:

| | accept | reject | accepted with a race | rejected without a race |
|---|---|---|---|---|
| first writing, before | 1,635 | 4,365 | 0 | 1,163 |
| first writing, now | 1,635 | 4,365 | 0 | 1,163 |
| handles, before | 1,479 | 4,521 | 0 | 1,319 |
| handles, now | 1,635 | 4,365 | 0 | 1,163 |

No verdict of the first writing changed. In the second, 201 race-free
programs are newly accepted, and 45 that main accepted are rejected: all
45 take a lock twice in one expression (`E0387`, which did not see the
lock through the handle) and would stop at run time. With the change the
two writings get the same verdict on every seed.

**Not followed.** A lock handle with no name (from a `recv`, a list, a
`var` field, `w.shared()`): its guards order nothing against another
name's, so a correct program is rejected when the object in the lock can
be written (manual 6.9.12).

### A channel of new objects (#1408)

Tasks of a loop that use one lock and each `send(shared Cell(i))` were
rejected twice over: the re-reach check of `window_node` paired the
guarded access with the "write" a send counts as, and the object the
starter took with `recv` had no identity, so it conflicted with what the
lock holds. Neither can be the same object: the sent value is made in the
send and named by nothing.

- `holder_scan_visit` records no access for a sent value that is not a
  binding and is new at every depth (`fresh_in` with `deep`).
- `recv_of_new`: `ch.recv()` is a new value for `fresh_in` when `ch` is a
  `channel_decl` (a local `val` made here, behind a handle or not), every
  mention of it in the function is the receiver of `send` or `recv`, and
  every sent value is such a new one. The binding that takes it then goes
  through the rules a `shared T(...)` local does (confined, private,
  renewed on each turn).

`verdict` states both: `sendn` is an access of nothing (the task has
still handed a handle on, so its `await` ends no window), and `recvh` on
a channel with only `sendn` sends and no callee yields an object only its
thread holds. One program in seven of the generator gets such a channel
(`results_channel`, drawn from a stream of its own so the others keep
their trees). Seeds 1 to 6,000, both writings alike: before, accept 1,407
and rejected without a race 1,457; now accept 1,503 and 1,361; accepted
with a race 0 in both. The 96 changed verdicts are all race-free programs
newly accepted. Seven `strict` remained, closed by #1505 (below).

### A send of a new object beside a task (#1505, #1420)

The seven `strict` programs left by #1408 (seeds 1178, 1586, 1847, 1858,
3221, 4983, 5983) had one cause: `holder_scan_visit` took a send of a
value made in the send and new at every depth as no access, but the walk
of the code beside the task (`window_node`) still counted it as an access
of an object with no identity. Five were reported by the holder window of
a task (a task holding a handle it took from a channel, through a field
or a lock guard, beside another task's `results.send(shared Cell(0))`),
two by the window of a sent handle (`pipe.send(cell)` and then
`results.send(shared Cell(0))` in the same task). `sent_access` now
answers for both: such a send is no access by whoever makes it. What the
send reads to make the object (`shared Cell(other.v)`) is an operand and
is met by the window as an access of its own
(`new_send_reads_unknown.iron`).

The model's `sendn` already said so. The generator now also makes some of
those objects from a field the sender reads (`('sendn', chan, read)`), and
has the first thread send one beside the running tasks
(`sends_made_from_reads`, a stream of its own). Stored cases
`1505_receiver_beside_new_send` and `1505_new_send_after_handle` (no
race) and `1505_new_send_reads_racing` (a race through the read).

| Seeds 1-6000 | accept | reject | accepted with a race | rejected without a race |
|---|---|---|---|---|
| main, generator of #1408, plain or handles | 1,503 | 4,497 | 0 | 1,361 |
| this, generator of #1408, plain or handles | 1,510 | 4,490 | 0 | 1,354 |
| main and this, generator of #1408, `--closures`, either writing | 386 | 5,595 | 0 | 1,720 |
| main, this generator, plain or handles | 1,482 | 4,518 | 0 | 1,333 |
| this, this generator, plain or handles | 1,491 | 4,509 | 0 | 1,324 |
| main and this, this generator, `--closures`, either writing | 382 | 5,599 | 0 | 1,687 |

The changed verdicts are the `strict` programs, all newly accepted; no
`strict` remains in any writing.

### Values that hide state (#1467, #1419)

A value whose type says nothing about what it holds crossed threads
unchecked: an object with a plain `func` field holding a closure that
writes a `var` it captured, in a task's capture, a task's result, a
`shared Channel[T]` and a `shared Mutex(T)`. `iron_thread_unsafe_type`
asked without `require_proof` treated every `func`, interface and type
parameter as thread-safe; the captures of a closure were looked at only
for a value that is itself a `func` with its lambda in view
(`iron_thread_unsafe_value`). Once the closure sat in a field, an element
or a payload, or came back from a call, nothing looked. The summaries did
record that the field crosses (`task-field(O.f)`), and nothing was
checked against the fact without a written `threadsafe`.

The calibration never produced it because the reference model had no such
value: every object in it was a `shared Cell`, and its one closure took a
named function. `thread_model.py` now has a `Counter` (a `func` field over
a captured `var`), held as it is and inside a `func` value, a list, an
optional, a tuple, an enum payload, a generic object and an interface
value, crossing by capture, result, channel, lock and a callee that
starts a task, or staying on one thread; `thread_fuzz.py --closures` adds
one to every program of a seed, from a stream of its own, so the trees
without it are unchanged.

| Seeds 1-6000 | accept | reject | accepted with a race | rejected without a race |
|---|---|---|---|---|
| main, either writing | 1,503 | 4,497 | 0 | 1,361 |
| now, either writing | 1,503 | 4,497 | 0 | 1,361 |
| main, `--closures`, either writing | 1,461 | 4,525 | 289 | 1,089 |
| now, `--closures`, either writing | 577 | 5,423 | 0 | 1,684 |

The 289: capture 71, result 115, callee 66, channel 23, lock 14 (14
programs that copy an interface value stop at `E0286` on main), in every
one of the eight ways the value is held (a lock holding a bare `func` was
drawn too rarely to race). No verdict of the programs without such a value
changed. Of the 595 more rejections with no race in the run, all are
programs in which the value does cross and the threads happen to be
ordered (an awaited task, a use before the spawn): the rule is on the
type, as it is for a pointer and a view, and follows no ordering.

The rule (`thread_safety.c`): the program's lambdas and implementing
types say what a `func` type and an interface may hide
(`iron_thread_hidden_build`, made when first asked). A lambda that
captures a `var`, a `heap` value, or a value with a pointer, a view or
hidden state in it makes its `func` type one that hides state; an object
that implements an interface and holds such a part does the same for the
interface. `part_of` reports such a type as `IRON_THREAD_PART_HIDDEN`
unless it is written `threadsafe`. `iron_thread_unsafe_type` asks in two
passes: first for what no ordering makes safe (pointer, view, hidden
state), looking through `shared` and `weak` handles, so that a handle met
first does not answer for the whole value; then as before. The same
answer serves a capture, a send, what a lock holds, a `task(parameter)`
argument and `frozen()`, which now judges a `Mutex` or `RWLock` field by
what it holds (#1419). A `func` value that is itself captured or sent is
judged by its closure when that is in view, and a `func` parameter is
left to the check of each call. A global that holds such a value is
recorded as read in the summaries (by `iron_thread_may_hide`, which asks
the type alone, so that a summary does not depend on the program's
closures), and a task that reads it is `E0380`. The cache keys a function
that starts a task, sends, or calls a function that gives an argument to
a task on the table (`iron_borrow_hidden_reach_hash`).

A closure that captures a `shared` handle to an object that can be
written is not this rule's: the handle is followed as an object the
value reaches (#1318).

Fixtures: `thread_hidden_{capture,result,channel,mutex,interface,wrapped,
global,argument}`, `thread_lock_field_hidden` (rejected),
`thread_func_values` (accepted, run under TSan); stored cases `1467_*`.

### Identity for what a local reaches (#1324)

Three correct shapes of #1318 were rejected because an object reached
through a field or a call had no identity. Each now has one rule, stated
the same way in `verdict` (tests/fuzz/thread_model.py).

**Private roots** (`private_root`, `reached_privately`). A local whose
initializer is new at every depth (`fresh_in` with `deep`: constructions
`T(...)` and `shared T(...)`, which are call nodes with a type callee;
list literals; factory calls with a clean summary and inert arguments;
a `moved_local`, a `val` with a new value named exactly once in the same
loop and closure nest) and whose every use passes `Confine` with `deep`
set (`deep_value_ok` for stores, `deep_call_ok` for calls: the summary
is complete, does not detach, touches no global, guarded object or
handle lock, the result type is inert (`type_inert`), and every other
argument is inert or new). What such a local reaches is reached through
nothing else, so:

| Where | Effect |
|---|---|
| `holder_record`, task side | an access rooted at a private capture is not recorded as unknown when the spawn runs at most once per declaration of the root (`once_per`: only tasks lie between, no loop inside the innermost), or at a private local of the task |
| `window_node`, starter side | an access rooted at a private local, not under a lock, is skipped |
| `task_uses_visit`, after a signal | a private local (captured or the task's own) may be named outside closures, nested tasks and defers |

The root binding itself stays under the capture window: any mention by
the starter while the task may write through it is reported as before,
which is what keeps `a.bump()` on both sides rejected. The `once_per`
condition is needed because the capture window's `task_writes` does not
see a write made through `box.c.bump()`, so two turns of one spawn would
otherwise both write through one outer root (`1211_loop_field`).

**Deep locks** (`reach_lock`, `guard_holds_deep`, `in_lock` in
thread_safety.c). Inside a `Mutex` or `RWLock` a `shared` or `weak`
handle is not an unsendable part at any depth; pointers, views and
closures still are. `reach_lock` strips field and index chains down to a
guard's `get()`, so `g.get().c.v` and the reach of `g.get().bump()` carry
the lock's tag on both sides. When the content reaches an object beyond
its direct handle, the guard rule (#1299) runs `Confine` with `deep`, so
no inner handle leaves the lock and no outer one enters; such a use has
its own message. `guard.set(v)` with an outer handle inside `v` stays the
unknown-identity case.

Rejected on purpose (fixtures `thread_private_*`, `thread_lock_deep_*`,
`thread_signal_own_object_starter`): a cell named twice, a handle stored
or passed in after construction, a handle read out, a root declared
outside the loop that spawns, the starter using the task's late object,
a twin handle outside the lock, a method that returns or takes a handle
under the guard, a write under a read guard.

Calibration over 6,000 generated programs (seeds 1 to 6000), with the
generator extended by `Mutex(Holder(x))` and by a handle taken out of a
holder: accepted with a race 0 before and after; rejected without a race
1,243 before, 1,106 (137 more correct programs accepted) after. Over the 3,262 `.iron` files under tests/, examples/, apps/ and the standard library (`ironc check --borrow-check`, main against the change) no program changes result besides the new fixtures. One existing fixture, `thread_holder_param.iron`, a correct program kept as a known rejection, became accepted (its holder was built from a new cell); it now builds the holder from a parameter, which is still rejected.

### Places of a local aggregate (#1110)

A rule that follows a value into a list, an object or a map keeps one fact
for the whole aggregate unless it can tell the parts apart. `borrow_places.c`
gives each element, field and entry of a local one identity, a *place*,
when the local cannot change in a way the rule does not see. It decides
nothing about what a place holds: the rule keeps a row or a holder per
place on its own state. It is shared, so that every rule that needs the
parts of an aggregate names them the same way.

| Local | Its places | What stores into a place |
|---|---|---|
| a list `[a, b]` or `[]`, not a fixed-size repetition | element i, for each value stored | the literal's elements, then each `push(v)`, or call `append(xs, v)` of a function whose summary says it appends its second argument, that is a statement of the declaring block or of plain blocks nested in it, in order |
| an object built by a positional construction of a type without type parameters or `init`, `copy` and `drop` blocks | one per field | the construction's argument for the field |
| `Map[Int, V]()`, empty | one per key used | `put(k, v)`, a statement of the declaring block or of plain blocks nested in it; `remove(k)` and `clear()` end entries |

An index or a key is a nonnegative decimal literal or a `val` chain to
one. A map may instead use one immutable binding (a `val` or a value
parameter) as the key of every operation: that is one entry, whatever its
value. A map that uses a literal key and a binding, or two bindings, may
have two names for one entry, and is not followed.

An access `xs[i]` or `o.f` is one of:

- *through*: a field selection on the part when it is a pointer or a
  `shared` handle, or a method call on it when it is a pointer: what is
  used is what the part points to;
- *call*: the part is called: `fs[0](x)`, or `o.f(x)` for a field of
  function type when the type has no method `f` (the call is the access);
- *copy*: the part, or a part of it held in place, is read as a value: an
  initializer, an assigned value, an operand, an argument to a value
  parameter of a declared function or method, an element of a literal, a
  result, a condition. An argument to a `var` parameter may be replaced
  and is not a copy; neither is a value object formatted into a string,
  which calls its `to_string`;
- *every*: the list is given to a function whose summary says it reads
  through each element (`total(xs)`): every element is gone through.

Any other use of the local gives it up: it has no places, and the rule
keeps its whole-aggregate fact. That covers passing or copying the local,
assigning it, iterating it, any other method on it (`len()` and
`is_empty()` of a list excepted), an index that is not a constant,
assigning a part or a part of it, taking its address, a method call on a
part held by value, a use inside a closure, a task or a `defer`, and a
local declared inside a closure of the function. A generic function, or a
method of a generic type, has no places: its tree carries the types of one
instance. An access past the last element stored names no place: it fails
at run time. A function has at
most `IRON_PLACE_LIMIT` (128) places; a local that would pass it is not
followed. A rule passes the part types it cares about, so locals of other
types cost one pass over the bindings and no walk.

What B1 keeps on places (`borrow_loans.c`, "Places of local aggregates"):

- An element that holds one pointer has a row of its own. It holds the
  `shared` object the stored pointer surely points into: the address of a
  field reached through the handle, through a function that returns its
  pointer argument, or the one pointer field of a value built by position.
  The list's own row forgets such loans (`forget_aggregate_rc`); the
  element's row keeps them, so a read of that element, a copy of it, or
  an `every` read after the last handle is gone is reported, and a read of
  another element is not. A row the list's own row already reports stays
  quiet.
- A `shared` handle stored in an element or a field, whose aggregate is
  only gone through, is a holder of its object (`borrow_rc.c`): a copy
  kept to itself until the aggregate goes out of scope, where it lets go;
  a result that points into the object it held last is reported there.
  A pointer taken through the place borrows from the object. With a weak
  handle in the function the holder is hidden, as a closure's is.
- An entry of a map whose value type has a `drop` has a row with what its
  value borrows. Its destructor runs at a `put` over it, at its `remove`,
  at `clear` and when the map goes out of scope; each is a use of the row
  as the destructor reads it, whatever ended what it borrows (a scope, a
  `free`, an arena reset or restore, a released `shared` object). Such a map is used by nothing else, so its
  own row is not used: what it holds is what its entries hold.

### Globals, and globals declared by destructuring (#1722, #1725)

`val (a, b) = e` at the top level is one declaration node with no name of
its own and the type of the tuple; each of its names is a global. The
summaries and the thread rule used to ask a global's name, its type,
whether it is a lock and who writes it of the declaration, so for such a
global: a function's summary listed nothing (`globals(w: a)` was missing,
and a task that wrote it through a function was accepted); a `Mutex` among
the names was no lock global, so a function that used it was not counted
as a write of what the lock holds (#1318 reopened); a task that read one
name was rejected because another name was written; and the messages
named the global `(null)`.

Every question is now asked of the name:

- a summary lists each name it touches (`iron_borrow_summary_add_global`
  takes the name; the names of one destructuring are separate entries with
  the same declaration), and `globals(w: a)` of a declared summary or a
  stub finds the declaration by any of its names;
- `global_type`, `global_is_guarded` and
  `iron_borrow_global_holds_handle` (borrow_threads.c) take the name and
  answer for its part of the tuple;
- the writers index and the once-per-global reporting are keyed by
  `global_key`: the declaration, or the slot of the name in a
  destructuring one;
- a lock global of a destructuring is named, as the lock of a callee's
  access, by a declaration of that name alone (`lock_global_node`), which
  `same_place` tells from the other names; `lock_place` gives a guard
  taken from it that name. A local destructuring is unchanged: a lock
  among its names has no identity.

Readers that only compare places (`borrow_operands.c`, the elision claim
of `borrow_reach.c`) still take the declaration as one place, which can
only add conflicts.

The model had no globals but one stored cell, so `thread_model.py` and
`thread_fuzz.py --globals` add them on a stream of their own: `shared
Cell`, `Int` and `Mutex[shared Cell]` globals, used by name, by a method,
under a guard and through functions (one or two calls deep), by tasks and
by the first thread; a lock global may be given an object the first
thread keeps a handle to, and two lock globals the same one. For the run a
global is a local of the first thread declared before everything else
(`model_view`); the documented rule for a global that is no lock is
`_global_verdict`. Each program is written twice, by destructuring and
with one declaration for each global, and the two must be answered alike
(`SPLIT`): that needs no model at all, and is what found most of the
above.

The new writing also found two holes that have nothing to do with
destructuring (#1725, item 4, and one more):

- a function's summary did not list a read of a `val` global, on the
  ground that nobody writes one. The object behind a `val` handle is
  written through it (`g.v = 1`, a write of `g`), so a task that read it
  through a function raced with the writer. A read is now listed unless
  the global is a `val` of a number, a `Bool` or a `String`
  (`global_value_is_plain` in borrow_loans.c). As a side effect a function
  that names a `val` lock, channel or atomic global now says
  `globals(guarded)`, as one that names a `var` one always did;
- a task that itself called a method on a global which assigns a field of
  its receiver was not a write of the global: `writes_of` listed
  assignments, list, map and set methods and `var` arguments only, while a
  function's summary counted the same call (`own_global`). `writes_of` now
  lists the receiver when the method's summary says it writes `self`
  (`written_receiver`), for the rule, the writers index and its hash.

Not closed (#1731, the owner's decision): a write through a handle read
out of a global (`touch(g)`, `val c = g; c.v = 1`) is a write of nothing
the rule follows. The stored case `1731_global_handle_argument` keeps it
as a known gap.

### Code the compiler runs for a value (#1725, #1755, #1756)

A `drop` block, a `copy` block and an `init` are calls with no call in the
tree, or with a node the rules did not resolve (`Res(1)` runs `Res.init`,
which `iron_borrow_callee_of` does not return; `iron_borrow_call_target`
does). B3, the thread rule and the summaries read calls off the tree, so
all three missed them: a value whose `drop` block empties a global list
could end inside a `for` loop over that list, an `init` could grow it, a
task could end a value whose `drop` block writes a global the first thread
writes too, and a function's summary did not list the globals the blocks
of its values touch. Only the operand rule knew the blocks, by type
(`blocks_of` in `borrow_operands.c`).

**Where a block may run.** `iron_borrow_blocks_at(n, read_in_place, &out)`
answers for one node: the `drop` and `copy` blocks of the type of an
expression (`iron_borrow_operand_blocks_of`: every block the type reaches;
for an interface, a function value or a generic type, every block of the
program), and for a lambda, a task or a parallel `for` the blocks of what
it captures by value, since the closure copies its captures where it is
written and ends them when it ends. An expression is skipped when it is
only looked into (`iron_borrow_blocks_note` marks these as it goes down
the tree): the object of a field access or of an index, the callee of a
call, the iterable of a sequential `for` over a list, and the receiver and
the arguments of a call whose target has a body in the build, when they are
a name, a field or an element. The name of a function or of a type is no
value. This is what the compiler does, measured rather than assumed:
`tests/integration/borrow_accept/blocks_not_run_by_reads.iron` prints from
both blocks of a type and its expected output shows that none of these
forms runs one. A parameter is lent, so the end of a function runs no block
for its parameters; the caller ends a temporary it passed, at the call,
where the temporary is an expression of that type. The rule is by type,
not by flow: any other mention of a value of such a type counts, also one
that in fact moves it. That only rejects.

**B3** (`borrow_structural.c`). The effects of a function include, for
every such expression in its body, what the blocks change of a global or
of what a `shared` handle refers to (`block_effects`, `effect_is_far`): a
block cannot name a local of the function that runs it, so nothing nearer
is added. The blocks are callees in the order the effects are computed in
(`callees_visit`), and `T(...)` and a construction resolve to `init`
(`call_restructures`, `effect_visit`). In the body under check, an
expression that may run a block which changes a list a `for` loop or a
lent element holds is E0377 at that expression, once for each block in a
function (`block_changes`, `report_block`):

```
error[E0377]: this value may be copied, replaced or ended here, which runs the `drop` block of `Res`: it changes list `items`, while a `for` loop over it is running
```

A lambda written as the argument of a callee that calls it is part of the
function that wrote it (`lambdas_run_by`, `run_now` in the effect walk):
`work()` that does `run(func() { items = [] })` changes `items`.

**A callee's own loop over a global.** `each(f)` that runs `for it in
items { f(it) }` over a global holds `items` while `f` runs, as a callee
that loops over a list it is given or over a field of its receiver always
did (#1723). `global_loops_during(table, decl, arg)` lists the global
lists, maps and sets a function iterates while it calls the function given
at `arg`: itself, in a lambda it gives to a callee that calls it, or by
handing the function on (to a function, a method, or every implementation
of an interface method; each function reached is read once, with no limit
on the depth). The caller treats each as held during the call for what the
function it gives changes (`global_loop_holds`), a lambda or a function
given by name. The hold is labelled "`each` runs the function it is given
in this `for` loop over it".

**`calls` through a lambda** (`borrow_callorder.c`). The summary fact
`calls(f)` was read off calls outside any lambda, so
`for x in self.items { brun(func() { f(x) }) }` did not call `f`, the
caller's lambda was not run during the call, and it could empty the list
(accepted on main also for a field of the receiver, which is not a global
at all). A lambda written as the argument of a callee that calls it is now
read as part of the body (`lambdas_of_call`), to any depth; what such a
lambda mentions of the parameters counts as used after the call inside it.
`iter_during_visit` reads the same lambdas for the loops over a parameter
and over a field of the receiver. A lambda that is stored, or given to a
callee that does not call it, is still no call: a function it captures is
kept, which E0328 answers on every build.

**The thread rule and the summaries.** In a summary the globals a block
reads and writes are the function's own (`block_effects` in
`borrow_loans.c`, with the same nodes and the same exemptions), so
`globals(w: counter)` appears on a function that ends a value whose `drop`
block writes `counter`. A task is checked against the blocks of every
expression in it and of what it captures (`check_block_globals` in
`borrow_threads.c`), reported as "task `w` runs the `drop` block of `Res`,
which writes the global `counter` without a lock".

The summaries are inferred callees first over the edges of the call graph
(`edge_visit` in `borrow_infer.c`). A function named as a value (`run(b)`)
was no edge, though the function that names it takes over what it does to
globals, so `a` that does `run(b)` had an empty summary when `b` was
declared after it and a full one when it was declared before (#1756). A
function named anywhere in a body, and every block of an expression in
it, is now an edge.

**The cache.** The key of a function mixes the summary of every block its
expressions may run (`key_visit`) and, for each function-typed parameter
of a callee, the loops that callee runs it in
(`iron_borrow_param_loops_hash`, since #2372 one hash of its loops over
its parameters, under its receiver and over globals), so a change of a
block or of a callee's loop invalidates the callers.

**Models.** `thread_fuzz.py --blocks` (a stream of its own, seed-stable for
the other writings) rewrites accesses of globals as the `drop`, `copy` or
`init` of an object, a function that ends such a value, or a function
given by name and declared after its user; the stored cases `1755_*` and
`1756_function_declared_later` pin the reduced programs. `prog_fuzz.py
borrow` has the area `blocks` (drawn only when `PF_BORROW_AREAS` names it;
`prog_fuzz_borrow_blocks` runs it): a global list, or a list in a field of
a global, changed under a loop by a block, an `init`, a lambda a callee
runs, or a function given to a callee that loops over the global, with
near misses that must be accepted.

Calibration over seeds 1 to 6000 in every writing, main against this
change: the plain, `--handles`, `--closures`, `--closures --handles`,
`--globals` and `--globals --handles` writings answer every seed as
before (accepted 1,491, 1,491, 382, 382, 118 and 118, none of them with a
race). In `--blocks` and `--blocks --handles` main accepted 385 programs,
50 of them with a race of the model; now 132 are accepted, none with a
race, and no program main rejected is accepted. The other 203 newly
rejected programs have no race in the model and are rejected by the rule
as documented (a task writes a global, or reads one a function writes),
as 1,637 programs of the `--globals` writing are. Built with main's
compiler under ThreadSanitizer and run six times each, 44 of the 50
reported a data race; the other six (seeds 70, 710, 973, 1207, 2463,
4762) did not in those runs. The area `blocks` of `prog_fuzz.py borrow`,
seeds 1 to 300: 160 programs built to stop at the run-time check and 140
near misses; main accepts all 300 and the 160 stop, this change rejects
the 160 and accepts the 140, which run to their end.

Not closed (#1760): a function of a library stub has no body, so the
loops it runs over the library's globals while it calls a function it is
given are not known to a consumer, and a lambda that calls a function of
the library which changes that global is accepted. The stub would have to
state the loop (`calls(f)` and `globals(r: items)` are there, the fact
that the one happens inside a loop over the other is not). A loop over a
list the function is given needs no such fact: the list is lent to the
call. Two older holes of B3 that a block reaches as any other change does,
found by probing this rule and not closed here: a function value held by
a local, a list element or a call result (#1763; the local `val` is closed,
see "A function value the code can see", the rest is open, in the thread
rule too), and a method that loops over a list of its receiver and changes
it through the global the receiver is (#1765, closed since: see "Two names
of one list across a call"). A third, a loop over a list reached through an
element of another list (#1764), is closed: see "A list inside an element"
below. Found on the way and filed: an assignment to a field of another
object inside an `init` is compiled as a first store, so the old value is
neither ended nor guarded by the run-time check (#1758); the generated
area leaves that shape out.

### A method that may change a captured `var` writes it (#1829)

The captured-`var` rule compared the writes `writes_of` lists, and for a
method call that list held only what is certain from the node (a method
of a list, a map or a set that changes it) and, for a receiver rooted at
a global, what the method's summary says (#1725). A method called on a
local was no write at all, so a task that changed a captured `var` object
through a method raced unseen with the code around it, with another task
and with the next turn of its own spawn, while the same write spelled as
a field assignment was `E0379`:

| Shape (all accepted before) | Example |
|---|---|
| a method that is not `readonly` or `pure` | `spawn { pos.add(1) }` beside `pos.add(1)`, `pos.total()`, `pos.qty` |
| the starter writes, the task reads | `spawn { pos.total() }` beside `pos.add(1)` |
| a method of a part, an element | `o.inner.set(3)`, `cells[0].bump()` |
| a field of `self` in a method | `spawn { self.book.add(1) }` beside `self.book.add(2)` |
| an interface value | `var c: Counter = Tally()`, `spawn { c.bump() }` |
| a `StringBuilder` | `spawn { sb.push_str("x") }` beside `sb.push_str("y")` |
| the method named through its type | `spawn { Cell.bump(c) }`; and `Cell.into(d, c)` with `c` a `var` argument, which was misread for globals too (`E0380`) |

`mutated_receiver` (borrow_threads.c) adds the receiver of such a call to
the list when it is rooted at a local. The fact it reads is the method's
tier, the one `E0235` asks a `var` receiver for: a method that is not
`readonly` or `pure` may change `self`, and `E0238` and `E0239` keep a
tiered method from doing so, so nothing of the body is read and the
verdict does not move when a body changes. An interface method with no
tier counts when some implementation of it has none either
(`iron_method_index_iface_may_mutate`, which the type checker now calls
too; the cache key of a function that makes such a call holds the
answer). A `StringBuilder` operation other than `len()` and `bytes()`
changes the builder. A receiver reached through a `shared` or `weak`
handle or a pointer is another object and is left to the rules for
those. `call_receiver` gives the receiver of both call forms, and
`call_args` lines the arguments of `T.m(x, a)` up with the parameters
after the receiver; before, the `var` argument of that form was looked
for one place to the left. Globals keep the summary (#1725).

The model's generator made a `var` hold an `Int` only. `thread_fuzz.py
--objects` (a stream of its own) makes every `var` of a program hold an
object or an interface value, used through a method, a method of a part,
the method named through its type, a function given it or a field, and
gives a program with no `var` one. Seeds 1 to 6,000:

| Writing | main: accept / reject / accepted with a race | with the fix |
|---|---|---|
| plain, `--handles` | 1,491 / 4,509 / 0 | the same, no seed changes |
| `--closures`, with and without `--handles` | 342 / 5,639 / 0 (19 `other`) | the same, no seed changes |
| `--objects`, with and without `--handles` | 1,480 / 4,520 / 221 | 1,208 / 4,792 / 0 |
| `--objects --closures`, with and without `--handles` | 381 / 5,601 / 64 (18 `other`) | 305 / 5,685 / 0 (10 `other`) |
| `--objects --globals` | 117 / 5,883 / 14 | 101 / 5,899 / 0 |

The 272 programs of `--objects` whose answer changed are all accepted
before and rejected now: 221 with a race in the model's run, 51 that the
documented rule rejects without one in that run. Each of the 6,000 object
programs is now answered as main answers the same tree with the `var`
holding an `Int` (assignments and reads), and for each of the 272 main
rejects that `Int` program. Extending the generator showed one place
where the model said more than the manual: a `var` used before an atomic
or channel signal made the model drop the signal, and the model let a
signal end the task's use of a `var`. Item 7 above now says what the
checker does and the manual says: only an `await` ends it.


### What `get` lends is a part of its collection (#2410)

`xs.get(i)`, `xs.get_unchecked(i)` and `m.get(k)` lend the value where the
collection keeps it when the value holds an interface value or a part
that is never copied (manual 6.8, 9.10; `iron_ast_get_lends`,
list_ownership.c). A method that changes its receiver, called on what is
lent, changes the collection. The thread rule and the rule for the turns
of a parallel `for` walked a place through fields and subscripts only, so
the call was no write of anything:

| Shape (all accepted before, in every mode) | Example |
|---|---|
| a task and its starter | `spawn { m.get(k).hit() }` beside `m.get(k).hit()`, `m.get(k).count()`, `m.len()` |
| the starter writes, the task reads | `spawn { xs.get(0).count() }` beside `xs.get(0).hit()` |
| two tasks | `spawn { m.get(k).hit() }` twice |
| a field that holds the collection, `self` in a method, a `var` parameter | `spawn { self.book.get(k).hit() }` beside `self.book.get(k).hit()` |
| a second binding of a handle | `val d = c`, `spawn { c.get(0).count() }` beside `d.get(0).hit()` |
| the turns of a parallel `for` (`E0208`, every build) | `for i in range(n) parallel { m.get(k).hit() }` |

The same programs written `xs[0].hit()` or `m.put(k, v)` were `E0379` and
`E0208`. `place_root`, `mutated_receiver` and `written_handle`
(borrow_threads.c) and `expr_root_ident` (concurrency.c) now step from
such a call to its collection, as they step from a subscript to its
list. A `get` that hands out a copy is a call like any other, and a
`readonly` or `pure` method on what is lent is a read, as before.

The same write made by a callee was not in its summary: a method whose
body calls `self.c.get(0).hit()` did not write `self`, and a function
that calls `g.get(0).hit()` did not write the global `g`, so a task that
called either on a global, and the turns of a parallel `for` in every
build, went unseen (`g.bump()` in a task beside `g.bump()`; `for i in
range(8) parallel { bump() }`). `scan_call` (borrow_loans.c) asks
`lent_root_slot` and `lent_root_of` for the two facts the thread rule
reads of a summary, `writes` and `changes`, and for the globals written;
the facts about pointers (`restructures`, `stale`, the loans) keep
`root_slot` and `root_of`, which stop at a call.

A turn of a parallel `for` that changes its own element through `get`
(`xs.get(i).hit()` on a list of interface values, where the call has
always run on the element in place) has no race and stays accepted: the
rule for a turn's own element (check_turn_elements, concurrency.c) reads
`xs.get(k)` and `xs.get_unchecked(k)` of a list that lends its elements as
the subscript `xs[k]`, for the write and for every other use of the list
in the body (`is_item`, `is_place_step`). So `xs.get(i).hit()` beside
`xs.get(i - 1).count()`, `xs.get(0).count()` or a loop over `xs` is
`E0208`, as it is written with subscripts; before, the `get` forms were
accepted and raced. What a map lends is never a turn's own: no rule
tells two keys apart, and a lookup in a table that another turn changes
is not a read of one value. A part of the own element written through a
second step (`xs[i].inner.get(0).hit()`) is `E0208` like
`xs[i].inner[0].hit()` (#2441). The thread rule's test for the own
element of a list in a `shared` object or a global (`turn_own_element`,
borrow_threads.c) reads the same two calls as the subscript, through
`iron_ast_lent_item_index` (list_ownership.c), which both files use.

Not changed: a method that is not `readonly`, called on what a `val`
collection or a parameter that is not `var` lends, is the receiver
question of #1832.

The model's generator had no such access. `thread_fuzz.py --lent` (with
`--objects`; a setting of the whole run that draws nothing) keeps the
object of every `var` in a list or a map of one entry and writes each
access through `get` or `get_unchecked`; the object holds a `nocopy`
part, so it is lent. The trees, the races and the documented verdict are
those of `--objects`. A program that starts a task its block does not
await uses maps only: a list such a task captures is `E0328` whatever the
task does. With `--turns` the `var` globals the turns use through
functions hold a list of one such object and the book global a map of
one. `suite` runs it plain, with `--closures`, with `--parallel`, with
`--turns` and in a default build, and `scripts/thread_calibration.py` has
eight writings of it. With `--elements` as well (`lent_elements`), the
lists whose elements the turns use hold such objects and every element
is reached through `get`: the turn's own is `xs.get(q)`, another turn's
`xs.get(0)`, `xs.get(1 - q)`, a loop over the list or the list given to
a function. Four more writings of the calibration and two groups of the
suite.

### A place in an object is written wherever it is (#2168)

Four places in `borrow_threads.c` decided, each in its own way, whether a
use of a handle writes the object it shares, and each knew fewer writes
than the language has:

| Where | What it counted as a write | What it missed (all accepted, all races) |
|---|---|---|
| the code beside a task, for an object reached with no identity (`window_node`) | an assignment whose target is a field directly on the handle; a call given the handle | `vh.c.inner.v = 7`, `vh.c.items[0] = 7`, `set7(vh.c.v)`; `vh.c.inner.bump()`, `Inner.bump(vh.c.inner)`, `vh.c.items.push(3)`, `m.put(k, v)` on a map the object holds |
| the task (`holder_scan_visit`) | an assignment or a method call at the end of the path, at any depth | `set7(holder.c.v)`; `Inner.bump(holder.c.inner)`, the same through a captured handle beside a read through a field |
| a second binding of a captured handle, and two turns of one spawn (`writes_of`, `task_may_write`) | the places rooted at the binding that are assigned, changed as a list or given to a `var` parameter | `alias.inner.bump()` and `Inner.bump(cell.inner)`: `mutated_receiver` stops at a handle, rightly for a captured `var` |
| a function asked whether it only reads through its `shared` parameter, and a handle from a read guard (`handle_use_writes`) | an assignment, a list change, a method of a part | `func reset(c: shared Cell) { set7(c.v) }`; `Inner.bump(c.inner)` |

#2158 closed the first shapes of each row, the `var` argument and the
deeper assignment, with a mark on the argument (`is_var_argument`) and a
walk from an assignment's target to the nearest handle. The others, a
method that may change a part and a method that changes a list, a map or
a set the object holds, were still accepted in all four places.

`handle_writes` is now the one list: for a node, the handles through
which it writes the object they share. The places are the ones
`writes_of` lists (an assignment's target, the receiver of a method that
changes a list, a map or a set, a place given to a `var` parameter), a
place marked as a `var` argument, and the receiver of a method that may
change the value it is called on (`changed_receiver`: not `readonly` or
`pure`, an interface method that may, a `StringBuilder` operation), in
both call forms, when that value is held in place and not behind a
handle. `written_handle` gives the object a place is in: the nearest
`shared` or `weak` handle on the way in from the place. Handles further
out are only read to get there, and the place itself may hold a handle:
assigning `h.c` writes `h`, not what `c` shares. A pointer on the way is
storage of the object that holds it. The code beside the task records one
write for each such handle, the task's scan does too (it keeps its older
test as well, which counts any method call at the end of a path as a
write, `readonly` or not: stricter than the rule, #2180), the windows of
a captured handle compare the handle when it is a binding, and
`handle_use_writes` asks the same list of places. A `var` argument is
written by the call, after every argument has been evaluated, so the
sites that follow the flow (`at_place` false) list it at the call:
`keep(mine.c.v, await t)` writes after the task has ended and is
accepted. The task's scan has no order and lists it at the place.
`take()` on a map or a set empties it and is in `written_place`'s lists
with the other changing methods (it was missing there too: a global map
taken by a task was not a write of it). Nothing new is read
from a callee: the `var` of a parameter and the tier of a method are in
the caller's cache key already (`callee_sig`, #1829), and so is the
answer of `param_only_read`.

The model's generator wrote every access of a cell as `h.v = 7`,
`eat(h.v)` or a method of the cell (and, with `--takes`, as a take of an
optional field). `thread_fuzz.py --places` (a stream of its own) writes
most accesses of a cell by its handle, a field or a list element as one
of nine others: `set7(x.v)`, `x.inner.v = 7`, `x.items[0] = 7`, the last
two as `var` arguments, `x.inner.bump()`, `Inner.bump(x.inner)`,
`raise_inner(x.inner)` and `x.items.push(3)`, each with a read of the
same place. The access is the one it was, so the run, the races and the
documented verdict are those of the plain program (only the signal of
6.9.8 asks for `h.f` itself). Seeds 1 to 6,000
(`scripts/thread_calibration.py`, main at dab4ea89 against the fix):

| Writing | main: accept / reject / accepted with a race | with the fix |
|---|---|---|
| plain, `--handles` | 1,491 / 4,509 / 0 | the same, no seed changes |
| `--closures`, with and without `--handles` | 382 / 5,599 / 0 (19 `other`) | the same, no seed changes |
| `--globals`, with and without `--handles` | 118 / 5,882 / 0 | the same, no seed changes |
| `--blocks`, `--deep`, with and without `--handles` | 132 / 5,868 / 0 | the same, no seed changes |
| `--values`, with and without `--handles` | 116 / 5,884 / 0 | the same, no seed changes |
| `--objects`, with and without `--handles` | 1,208 / 4,792 / 0 | the same, no seed changes |
| `--objects --closures` | 274 / 5,716 / 0 (10 `other`) | the same, no seed changes |
| `--unfollowed`, with and without `--handles` | 83 / 5,917 / 0 | the same, no seed changes |
| `--takes` | 1,485 / 4,515 / 0 | the same counts |
| `--places`, with and without `--handles` | 1,503 / 4,497 / 19 | 1,482 / 4,518 / 0 |
| `--places --closures` | 342 / 5,639 / 3 (19 `other`) | 339 / 5,642 / 0 (19 `other`) |
| `--places --objects` | 1,212 / 4,788 / 9 | 1,201 / 4,799 / 0 |

Before #2158 the same writing gave 1,540 / 4,460 / 43: that change
closed 24 of the 43. The 21 programs of `--places` whose answer changes
now are all accepted before and rejected after: 19 with a race in the
model's run, 2 that the documented rule rejects without one in that run
(`loose` on main). Main rejects the plain writing of every one of the 21
seeds. After the fix the 6,000 programs give no `MISSED`, `loose` or
`strict`. A race here is one of the model, which like the rule takes an
object for one place: of the 19, 9 are reported by the thread sanitizer
when built with a compiler that accepts them; in the others the two
threads touch different fields of the one object (`x.inner.bump()`
beside `eat(x.v)`), or did not overlap in the runs made. The nine
fixtures that main accepted (eight `thread_place_*.iron`, two of them
the `take()` of a map and of a set, and `thread_global_map_take`) each touch one field or one collection from both threads, and each is
reported by the sanitizer.

### The turns of a parallel `for` are threads beside each other (#1830)

A parallel `for` was a task to the thread rule in one respect only: what
its body captures had to be thread-safe (`check_captures`). Its turns
were never compared with each other. The comment in `threads_visit` gave
the reason: `E0208` (concurrency.c, every build) rejects a body that
writes an outer binding. `E0208` reads the body alone, and it did not
see through a `shared` handle: `method_call_mutates` took the type of the
receiver, found a handle and not an object, and answered no. So

```
val ledger = shared Ledger()
for i in range(100000) parallel {
    ledger.add(i)
}
```

was accepted in all three modes, and every turn pushed to one list
(`realloc(): invalid old size`, or a wrong count). The same write was
accepted one step removed, where `E0208` cannot see it at all:

| Shape (all accepted before) | Example | Now |
|---|---|---|
| a method through the handle | `ledger.add(i)` | `E0208`, every build |
| a method of an interface value, a method named through its type | `var c: Meter = Tally()`, `c.tick()`; `Tally.bump(count)` | `E0208`, every build |
| a function given the handle | `add_to(ledger, i)` | `E0379` |
| a copy of the handle made in the turn | `val l = ledger`, `l.add(i)` | `E0379` |
| a handle read from a field, an element, a `weak` handle | `desk.book.add(i)`, `books[0].add(i)`, `w.shared()` | `E0379` |
| the loop variable of a list of handles | `for b in books parallel { b.add(1) }` with one object twice in the list | `E0379` |
| a lock the turn declares | `val m = Mutex(ledger)` in the body, then a write under `m.lock()` | `E0379` |
| a task or a closure of the turn that writes an outer `var` | `spawn { n = n + 1 }` in the body, awaited there | `E0379` |
| a task the turn starts and does not await | `spawn { ledger.add(i) }` in the body, `ledger` used after the loop | `E0379` |

**`E0208`.** `method_call_mutates` takes `through_handle`: for a parallel
`for` an optional and a `shared` handle are the object they share. A
spawn keeps the old answer (the W0604 warning is not widened here). An
interface receiver is answered as `E0235` and the thread rule answer it
(the tier of the signature, else `iron_method_index_iface_may_mutate`),
and `T.m(x, ...)` with `m` a method that is not `static`, `readonly` or
`pure` is a mutating call on `x`.

**The thread rule.** `check_turns` (borrow_threads.c) runs for each
parallel `for` after `check_captures`. The two turns are the two tasks
of one spawn in a loop, and the checks are the ones that pair has:

- *Outer handles.* `TurnWrites` walks the body for writes (`writes_of`,
  `call_accesses`, `sent_value`: the lists the rest of the rule uses) and
  keeps those whose root is a binding declared outside the loop that
  reaches a `shared` object that can be written. One is enough: every
  turn holds the binding. Not kept: an access under a lock that is the
  same lock in every turn (`lock_of_every_turn`: `lock_place` names it
  and its root is declared outside the loop), and the turn's own element
  (`xs[i]`, `i` the loop variable of a loop over a range, as `E0208`
  has it).
- *Outer `var`s.* The body's own writes are `E0208`. A write in a task
  or a closure of the body is not (E0208 does not enter them), and is
  reported here.
- *Objects with no identity.* The holder scan of #1268 (`HolderScan`)
  runs with `turns` set: the loop variable belongs to the turn
  (`holder_own`), nothing is private because it is declared once per
  turn (the other turn declares one too, and both may hold one object),
  and a pair of uses conflicts when one writes, they are of one type and
  no lock of every turn orders them. A local of the turn that holds a new
  object and keeps it (`turn_local_private`, the `Confine` walk with
  tasks and parallel loops nested in the turn counted as inside) is the
  turn's own.
- *A task left running.* `run_window` rooted the window of a task at the
  innermost thread scope, and the body of a parallel `for` is one, so a
  task a turn started and did not await was followed to the end of the
  body and no further. The root is now the innermost scope that is not a
  parallel `for`: the loop returns when the turns have, not when their
  tasks have.

**Turns that run one at a time.** `prog_fuzz_sync` writes a `shared Map`
from every turn under a lock that holds something else:

```
val lk = Mutex(0)
for i in range(20) parallel {
    val g = lk.lock()
    mp.put(key, mp.get_or(key, 0) + i)
}
```

No two turns are beside each other there, main accepted it in every
mode, and seeing through the handle would have made it `E0208`.
`iron_parallel_for_one_turn_at_a_time` (concurrency.c) recognises the
shape exactly: the first statement of the body (after the binding of the
element, for a loop over a list) is `val g = l.lock()` or `l.write()`
with `l` a `val` or a parameter that is not the loop variable, `g` is
named only as the receiver of `get()` and `set()` (so the guard is never
moved and is held to the end of the turn), and the body has no `spawn`
and no `defer`. For such a loop the three new cases of `E0208` are off
and `check_turns` returns at once. What `E0208` rejected before it still
rejects there (`cell.v = 7`, a write of an outer `var`): race-free, and
main's answer (#2237). A lock taken after the first statement, a read
lock, a lock that is an element (`gates[i % 2].lock()`) or the loop
variable, and a guard given to a call leave the loop checked as any
other (`parallel_for_lock_not_first`, `parallel_for_lock_of_the_turn`).
The model has the statement (`('turnlock', lock, guard)`: the run holds
the lock for the rest of the turn, the verdict does not compare the two
turns), and the generator makes it the first statement of one loop in
five that has an outer lock its turns do not name (a stream of its own).

When the body also writes an outer binding itself, `E0208` is the report
and `check_turns` says nothing (`iron_parallel_for_writes_outer` runs the
concurrency walk on the loop with a scratch list; the borrow pass runs
first, and one error for one write is enough).

**The model.** `('pfor', body)` was a statement the generator could
make, and the model ran it as one thread. It is now two turns: `races`
runs the body twice as two threads started together and joined at the
end of the loop, and `verdict` walks it as the two tasks of one spawn
(rule 3), with the loop variable an object of no identity, a lock
declared in the turn another lock in each turn, and a task the turn
leaves running open after the loop. `thread_fuzz.py --parallel` (a
stream of its own, so the trees of every other writing are the ones they
were) adds one or two parallel loops to a program, alone or beside its
tasks, in a loop or not, over a range or over a list of handles. A turn
uses an outer object by a method, a function given it, a copy, a holder,
an element, the loop variable, under an outer lock or a lock of its own,
in a task (awaited or not), a closure or a parallel `for` of its own; or
it uses only what it declares. Seeds 1 to 6,000:

| Writing | main: accept / reject / accepted with a race / rejected without one | with the fix |
|---|---|---|
| plain, `--handles` | 1,491 / 4,509 / 0 / 1,324 | the same, no seed changes |
| `--closures`, with and without `--handles` | 342 / 5,639 / 0 / 1,727 (19 `other`) | the same, no seed changes |
| `--globals`, with and without `--handles` | 118 / 5,882 / 0 / 1,637 | the same, no seed changes |
| `--blocks`, `--deep`, with and without `--handles` | 132 / 5,868 / 0 / 1,623 | the same, no seed changes |
| `--values`, with and without `--handles` | 116 / 5,884 / 0 / 1,639 | the same, no seed changes |
| `--unfollowed`, with and without `--handles` | 83 / 5,917 / 0 / 1,672 | the same, no seed changes |
| `--objects`, with and without `--handles` | 1,208 / 4,792 / 0 / 1,062 | the same, no seed changes |
| `--objects --closures` | 274 / 5,716 / 0 / 1,455 (10 `other`) | the same, no seed changes |
| `--places`, with and without `--handles` | 1,482 / 4,518 / 0 / 1,333 | the same, no seed changes |
| `--places --closures`; `--places --objects` | 339 / 5,642 / 0 / 1,730 (19 `other`); 1,201 / 4,799 / 0 / 1,069 | the same, no seed changes |
| `--parallel`, with and without `--handles` | 3,038 / 2,962 / 857 / 536 | 1,920 / 4,080 / 0 / 797 |
| `--parallel --objects` | 2,510 / 3,490 / 698 / 421 | 1,593 / 4,407 / 0 / 640 |
| `--parallel --places` | 2,966 / 3,034 / 792 / 543 | 1,913 / 4,087 / 0 / 804 |

(`scripts/thread_calibration.py`, which now runs the parallel writings
too, main at 580b96fe against the fix. The `--takes` writings, new
compiler only as the script has it: no accepted race.)

The 1,118 programs of `--parallel` whose answer changed are all accepted
before and rejected now: 857 with a race in the model's run (`MISSED`),
261 that the documented rule rejects without one in that run (`loose`);
with `--objects` 698 and 219, with `--places` 792 and 261.
438 of the 6,000 have turns that run one at a time: 216 are accepted (no
race), 206 are rejected for what the rest of the program does, and 16
are `strict` (#2237: `E0208` for a field assignment or an outer `var`
under the lock, as on main). One more seed (3483) is `strict` on both
compilers, by a check that was there before: a task outside the loop
holds a received handle (no identity) while a turn uses an object of its
own that a task of the turn captured. `--parallel --objects` is what
found the interface and through-the-type calls `E0208` missed.

**Known over-rejections.** A value the turn makes with a function called
on a type name (`val j = Json.int(i)`, then `j.int_or(0)`) is not seen as
new (#2214, `tests/integration/v4/regressions/parallel_for_static_calls.iron`
is in `rejections.txt` for it), and `len()` of a list field reached
through a handle with no identity counts as a write (#2180). Both were
there for a spawn in a loop and now reach the turns too.

**Not closed here.** A default build runs `E0208` and not the thread
rule, so the shapes of the table that are `E0379` are still accepted
without `//iron:borrow` or `--borrow-check` (#2216, the owner's). A turn
that reads another turn's element (`out[i] = out[0] + 1`) was accepted in
every mode (#2215): the next section.

### The other elements of a list whose own element a turn writes (#2215)

`xs[i]` with `i` the loop variable is the turn's own element, and
`E0208` and `check_turns` both leave a write of it alone. Nothing looked
at what else the body does with `xs`:

```
for i in range(20000) parallel {
    out[i] = out[0] + " and more text to allocate {i}"
}
```

Turn 0 writes `out[0]` while every other turn reads it (a ThreadSanitizer
report in each run; with strings the reader copies a string the writer
frees). The owner's decision (2026-12-17, on the issue): a body that
writes `xs[i]` may not index `xs` by anything but the loop variable,
iterate it, or hand the whole list to a call.

**The rule (`check_turn_elements`, concurrency.c, every build, `E0208`).**
Each place the body writes that `E0208` lets through as an own element is
kept (`writes_own_element`, the four sites that asked `is_own_element`).
When the walk of a parallel `for` is done, every use of a root binding
with such a write, anywhere in the body (a condition, an argument, a
`defer`, a lambda, a task, a loop inside it), is compared with the
write. A place is its root binding and its steps, a field or an index
each; the write is `L[i]` with `[i]` at step `d`. A use is apart from
every other turn's write when

- its step `d` is `[i]` too (`xs[i]`, `xs[i].v`, `g[k][i]` beside
  `g[0][i] = ...`): the two turns differ at that step;
- it differs from the write at one step by two field names or two
  integer literals (`b.ys[0]` beside `b.xs[i] = ...`, `g[1][0]` beside
  `g[0][i] = ...`): another part of the value;
- it is the receiver of `len()` on a list and has at most `d` steps: no
  write of an element changes the length of the list or of a list around
  it.

A place has as many steps as it is written with (none is too deep to
compare), and an integer literal is compared by its value, which the
lexer keeps in decimal whatever its writing (`g[010]` is `g[10]`).

**Another name of an element.** The variable of a `for` over a place
(`for row in g`) around the parallel loop is the element in place. A use
rooted at it is compared as the place the loop is over, one step for the
element (the loop itself: it is `[i]` of no turn and apart from nothing)
and the steps of the use: `row[0]` beside `g[0][i] = ...` is `g[?][0]`
and is reported, `row[i]` and `row.len()` are not, and `row` of a loop
over `b.ys` beside `b.xs[i] = ...` is apart by the field. Loops nest
(`for cell in row`). A loop over something that is not a place (a call,
a view) reaches anything of every binding its iterable names. A number
or a Bool is read into the variable when the turn of that loop starts
(the generated C captures it by value) and is not followed; `range` has
no elements. A loop inside the body is not expanded: its iterable is a
use the walk comes to. The model does not write this shape (its lists
hold `Int`); it is guarded by the marked lines of
`tests/compile_fail/parallel_write_other_element.iron` alone.

Everything else is reported at the use, with the write as the related
place and the two ways out in the help (a plain `for`; a copy taken
before the loop). A value is a tree, so two places that differ at a step
do not overlap. The rule is local: it reads the loop body and nothing
else, and so rejects a read of an element no turn writes
(`if i != 0 { xs[i] = xs[i] - xs[0] }`), as decided.

Three holes of the same family are closed with it, each accepted in
every mode before:

| Shape | Example | Now |
|---|---|---|
| a binding with the loop variable's name | `for i in range(2) { xs[i] = 7 }` or `val i = 0`, `xs[i] = 3` in the body | `E0208`: `is_par_loop_var` asks what the identifier resolves to |
| the loop variable assigned | `xs[i] = 1`, `i = 2` | `E0208`: the body has no own element (flow is not followed) |
| a parallel `for` in the body | `for j in range(4) parallel { xs[j] = i }` in a turn | `E0208`: every outer turn runs the inner loop, so its own element must have the outer loop variable as an index too (`g[i][j]`); the kept writes of a loop are looked at again by each parallel loop around it |

Turns that run one at a time (`iron_parallel_for_one_turn_at_a_time`) are
not looked at. A write that is not an own element is reported as before
and not a second time as a use.

**Through a second handle (`check_turns`, borrow_threads.c, `E0379`).**
The rule above follows one root binding. When the list is in a `shared`
object, another binding may hold the same object:

```
val board = shared Board()
val again = board
for i in range(20000) parallel {
    board.names[i] = again.names[0] + "..."
}
```

`TurnWrites` leaves the own element alone and the holder scan paired two
uses only when one of them had no identity. Two bindings from outside
the loop (`how == NULL`, two symbols) of one type, one of them written,
now conflict unless one of the two is `binding_sole`: a `val` or `var`
with a new object that no other binding, field, element, closure or
callee ever holds (the `Confine` walk with `anywhere`: a use in any task
or parallel `for` of the function is a use by the binding, a lambda is
not). A write through such a pair that is not an own element was `E0379`
already. Through one binding the use is `E0208` above.

**The model.** `('slots', name, how)` declares a list, a `shared Board`
that holds one, or a second binding of a board; `('elem', name, form)`
in a turn is the write of the own element (`name[q] = name[q] + 1`), a
read of it, `len()`, or one of the ways to another element (a literal
index, `1 - q`, the list given to a function, a loop over it). The run
gives each element a place of its own and each turn its index;
`_element_verdict` states the rule. `thread_fuzz.py --elements` (a stream
of its own; a setting of the whole run as `--takes` is) declares two
lists and up to two boards with second bindings, puts such statements in
the parallel loops over a range that `--parallel` made (those inside a
turn included, after the lock of turns that run one at a time) and adds
one loop of its own. `suite` runs it plain, with `--parallel` and with
`--handles --parallel`, 300 seeds each.

**Calibration** (seeds 1 to 6000, main 72a9d478 against the change). The
25 writings that existed give the same answer for every seed with both
compilers, and the four `--takes` writings accept no program with a
race. The three new ones:

| Writing | main: accepted with a race | change: accepted with a race | change: accept / reject | rejected without a race, main / change |
|---|---|---|---|---|
| `--elements` | 725 | 0 | 697 / 5303 | 662 / 682 |
| `--parallel --elements` | 986 | 0 | 832 / 5168 | 392 / 426 |
| `--handles --parallel --elements` | 986 | 0 | 832 / 5168 | 392 / 426 |

2792 seeds change, every one from accepted to rejected: 2466 by `E0208`
and 238 by `E0379` are programs the model runs into a race (7 of them
the generator had listed as a known gap), and 88 by `E0379` are programs
with no race in the run: the second binding of a `shared Board` that the
rule cannot tell from the first (two bindings, neither the only holder
of a new object). No seed is newly accepted.

**Not closed here.** A checked pointer taken before the loop is another
name of what it points to, and so is one kept in an object the body uses
(#2329, closed below for the checked modes). `self` and a parameter that are one object
(`b.run(b)`, #2305, closed by the next section): the method's turns write
`self.xs[i]` and read `o.xs[0]`. A write of an outer binding before a declaration of the same
name in the body (#2306, `E0208` compares names). A default build does
not run the thread rule, so the second handle is accepted there, and so
is a function that reads a global list whose own element the turn writes
(#2216). A parallel `for` in a lambda, a task or a `defer` is not walked
at all (#2301). A write through `view_mut()` of an outer list was not a
write `E0208` saw, own element or not (#2323, closed: the next section).

### A writable view is a write of the list (#2323)

`E0208`, the thread rule and the purity tiers each asked "does this
built-in list method change its receiver?" of a list of names of their
own (`list_method_mutates` in concurrency.c and in borrow_threads.c,
`is_list_mutator` in effects.c). All three had `push` to `set_unchecked`
and none had `view_mut`, `spare`, `commit` or `free`. A write through a
view names the list nowhere: the place written has the view as its root,
a call result or a binding of the turn.

```
for i in range(20000) parallel {
    xs.view_mut()[0] = "turn {i} writes element zero"
}
```

Accepted in the three modes, 7 ThreadSanitizer reports in one run.

**One list.** `iron_list_method_changes` (borrow_builtins.c) is the one
answer for the three passes. `view_mut()` is in it: taking the view is
the write, whatever is done with the view afterwards, since following a
view to its writes (a `val`, a function given it, `slice()`) is what the
three passes do not do and need not. `spare(n)` grows the storage,
`commit(n)` changes the length, `free()` gives the storage back.
`test_borrow_builtins` asks every built-in list method (the summaries,
the list intrinsics, the names `resolve_array_builtin_method` types) to
be a read or a change, so a method added later is classified or the test
fails.

**The passes that still had their own list (#2745, #2782).** The view
check (`collect_changes`, view_check.c) lacked `set_unchecked` and
`free`, list ownership (list_ownership.c) lacked `set_unchecked`, and the
loans (borrow_loans.c) knew `push` and `insert` only. They now ask the
same table: `iron_list_method_changes`, and `iron_list_method_stores` for
a method that stores its last argument in the list (the summaries that
say `value>self`: `push`, `insert`, `set`, `set_unchecked`).

| Pass | Was accepted | Now |
|---|---|---|
| view check, every build | a view read after `xs.set_unchecked(i, v)` or `xs.free()` (freed memory) | `E0370` (#2771) |
| list ownership, every build | `xs.set_unchecked(i, v)` of a list, a table or an object that holds one and is still owned (freed twice), or of a `nocopy` object (its `drop` ran twice) | `E0328`, `E0286`, as for `set` |
| loans, checked modes | a pointer given to `set` or `set_unchecked` of a list and read there after what it points to ended (stopped at run time) | `E0376`, `E0378`, as for `push` and `xs[i] = p` |
| loans, checked modes | a function whose only store of its pointer parameter is `set`, `set_unchecked`, `put` or `add` on a global or behind a handle: `scan_call` saw no reason to follow the parameter, so its summary had no `escapes(p)` | `E0378` at the caller |

`test_view_change_matrix` writes every method of `LIST_CHANGES` under a
view, by how the list is reached, and reads the names out of
borrow_builtins.c: a method that is added there fails it until it has a
column or a reason. `pf_borrow.py` draws the two `set` spellings in its
`life` family, `pf_borrow_areas.py` draws `free` and `set_unchecked` under
a view.

**What each pass gains.**

| Pass | Was accepted | Now |
|---|---|---|
| `E0208` (concurrency.c, every build) | `xs.view_mut()`, `xs.spare(n)`, `xs.commit(n)`, `xs.free()` on an outer list in the body, also in a field, behind a handle, on an array of fixed size | `E0208`; `xs[i].view_mut()` is the turn's own element as before |
| `E0208` | a call in the target of an assignment (`xs.view_mut()[0] = v` has no binding as its root, and `mine[ys.pop()] = v` has a local one): the target was not walked | the target is walked as the value is |
| `E0208` | every `StringBuilder` operation on an outer `var` builder; `take()` of an outer map or set | `E0208` (`method_call_mutates`), as the thread rule and the tiers had them |
| thread rule (borrow_threads.c) | a task and its starter that both write a captured `var` list through `view_mut()`; a function that writes a global list through `view_mut()`, `spare()`, `commit()` or `free()`, called by two turns or by a task and its starter | `E0379`, `E0380` (`written_place`) |
| thread rule | a function that changes a global `StringBuilder`, called by two turns | `E0380`: `writes_of` asked the method's summary, and an intrinsic has none |
| purity tiers (effects.c) | a `pure` method that calls a function which writes a global list through `view_mut()`, `spare()` or `commit()` | `E0242`: `receiver_may_change` tested for an intrinsic before it tested for a list, and the three are intrinsics |

A view declared outside the loop was already kept out of the body
(`E0379`: a view cannot cross threads), and a `readonly` method cannot
take a writable view of a field (`E0266`), so a method that hands one
out is a method that may change its receiver.

**What is rejected without a race.** A body that takes `xs.view_mut()`
and writes only `v[i]`, or only reads through it. Following the view to
see that would be a second rule; `xs[i] = ...` and `xs.view()` say the
same. Turns that run one at a time are held to it as they are to
`xs[0] = ...`.

**Model.** `--views` (thread_fuzz.py, thread_model.py) writes, over the
lists of `--elements` and on a stream of its own: a writable view used
to write element 0, the own element, or only to read, bound or given to
a function; `spare()` with `commit()`; a read-only view of the own
element. Fixtures: `tests/compile_fail/parallel_write_writable_view.iron`
(26 marked lines, default, `on` and `strict`),
`tests/compile_fail/borrow/thread_task_writable_view.iron`,
`thread_global_writable_view.iron`, `thread_global_spare_commit.iron`,
`thread_global_list_free.iron`, `thread_global_builder.iron`,
`tests/compile_fail/pure_calls_global_view_write.iron`, and what stays
accepted in `tests/integration/borrow_accept/thread_parallel_for_views.iron`
(under ThreadSanitizer in `test_borrow_tsan`).

### A parallel `for` captures no checked pointer (#2329)

A checked pointer taken before a parallel `for` is a second name of what
it points to. The element rule (#2215) knows a list by its root binding,
so `book.xs[i] = p.xs[10000]` with `val p: *Book = book` was the race of
#2215 under a name the rule does not follow, accepted in every mode. So
were the pointer in a field of an object built before the loop, in an
optional, in a list, a pointer to one element of a fixed array, and a
pointer kept in a `val` from a pointer parameter (the call rule of #2305
sees the parameter, and the loop names the local).

**Cause.** `check_captures` asked `iron_thread_unsafe_type` with
`allow_ro_ptr` for every task that is waited for, and a parallel `for` is
waited for. The allowance is right for a spawn that is surely awaited:
the starter does nothing between the spawn and the await that the window
does not see. It is wrong for the turns of a loop, which are code around
each other, and one of which may write its own element.

**Rule** (decided on the issue, option 1). Under the thread rule a
parallel `for` that captures a checked pointer, or a value whose type
holds one, is `E0379`, as a task that is given one is. `check_captures`
passes `allow_ro_ptr` for a spawn only. It is stated by the type of the
capture and reads nothing else, so it also rejects a body that only
reads through the pointer while no turn writes. A function whose
parallel `for` uses a pointer parameter was already `E0379` at every
call (borrow_tasks.c); it is now reported in the function as well, which
is where the loop is.

**What is not changed.** A spawn surely awaited may still capture a
pointer. A pointer the turn takes itself is the turn's own. The report is
an error of a borrow-checked function and of the checked modes: a default
build with no marker still accepts the loop (#2429).

**Model.** `--pointers` (thread_fuzz.py, thread_model.py), on a stream of
its own and with any other flag, adds lists that a turn reaches under a
second name made before the loop: a list in an object and a pointer to
the object, in a local (`val far1: *Slots = shelf1`) or in a field
(`Peek(shelf1)`), and a list of lists with a plain `for` over it around
the parallel one (`for row1 in grid1`), whose variable is a row in place.
The second was already held to the element rule (`E0208`, manual 7.4)
and had no generator. A loop that names a pointer is rejected whatever
it does; the row is held to the own element and `len()` when a turn
writes its own element of a row. On main the writing finds the hole in
16 of the first 300 seeds (accepted with a race) and 15 more that the
rule as decided rejects and main accepts without a race.

Fixtures: `tests/compile_fail/borrow/thread_parallel_for_pointer_capture.iron`,
`_in_field`, `_optional`, `_array_element`, `_from_parameter` (each
races under ThreadSanitizer when built by the compiler before the fix)
and `_read_only` (rejected without a race), named `thread_...` and not
`parallel_for_...` because `test_parallel_turns_every_build` holds every
`parallel_for_*` fixture that expects `E0379` to a default build, which
this report is not yet (#2429);
`tests/conventional/reject/tasks/parallel_for_reference_bar_pointer.iron`;
and what stays accepted in
`tests/integration/borrow_accept/thread_parallel_for_pointer_near.iron`
(under ThreadSanitizer in `test_borrow_tsan`).

### One value under two names of a function with a parallel `for` (#2305)

The element rule (#2215) knows a value by its root binding. Two roots a
function is given, its receiver, a parameter, a global it names, are two
values in its body and one when its caller makes them so. `b.run(b)` makes
`self` and `o` one object, and `self.xs[i] = o.xs[0]` in a parallel `for`
of `run` is the race of #2215 under two names; it was accepted in every
mode. So were a list and the object that holds it (`fill(b.xs, b)`,
`b.run(b.xs)`), a part and the whole (`into(d, d.book)`), two `var`
arguments of a type that owns no list (`E0328` compares two identifiers
of a type that owns one), a pointer parameter given the receiver, the
receiver that is the global the method reads, and each of these through
functions that hand the value on. Nothing in `run` is wrong for any other
argument, so, as for #1765, the fact belongs to the call.

**The fact.** A *turn fact* of a function (`TurnFact`, `turn_fact_record`
in `concurrency.c`) is a pair the element rule would have compared had the
two roots been one: an own element a parallel `for` of the function
writes, under one root, and a use in the body of that loop under another.
The roots are the receiver, a parameter and a global; two globals are
never one value and a local is its own value. It is read off the walk of
the rule itself (`turn_use`), so a use is exactly what the rule calls a
use, the variable of a loop over a place included, and a loop in a
lambda, a task or a `defer` of the function gives its facts as any other.

**At a call** (`turn_call_facts`, for a function, a method named on a value
or through its type, an `init`, every implementor of an interface method,
a method a `patch object` gave another type) each fact of the function
called is placed through the receiver and the arguments
(`turn_ref_at_call`). An argument is a place when it is a binding, fields
and elements of one, `xs.get(k)`, a view of one, the address taken of one
for a pointer parameter, or the variable of a `for` over one; anything
else is a value of its own. When the two places have one root in the
caller the three ways apart of the element rule are asked of them
(`turn_fact_hits`: the same step is `[i]`, two field names or two literal
indexes differ at a step, `len()`), and the call is `E0208` when none
holds. When they have two roots that the caller's callers can name, the
pair is a fact of the caller, so it reaches the call that makes the two
one however many functions hand the value on (`check_turn_facts`: every
call of the program once, then a worklist; it runs only when some
parallel `for` gave a fact).

```
error[E0208]: cannot call 'B.run' here: its receiver and its parameter 'o' reach one value in this call ('b'), and its parallel for writes 'self.xs[i]' in every turn while it uses 'o.xs[0]': another turn may be writing what that reaches (E0208)
```

**Only shared memory counts.** A parameter that is not `var`, and the
receiver of a `readonly` or `pure` method, are given the value in a C
struct of their own: the fields, a fixed array and a bounded vector in
them are a copy taken at the call, and the elements of a list, what lies
behind a handle or a pointer, and what a view is of are the caller's. A
`var` parameter, the receiver of a method that may change it, a global, a
pointer given the address of a place and a view are the place itself. So
each place of a fact keeps the step at which it was last copied (`copy`),
each step says whether it leaves the bytes of the value it steps from
(`heap`), and the use reaches what the turns write only when the written
element lies behind such a step at or below the last copy. `b.run(b)`
with `xs: [Int; 8]` and a parameter that is not `var` is accepted and has
no race (the parameter reads its snapshot); with `var o`, or `xs: [Int]`,
it is rejected. `tests/integration/borrow_accept/thread_parallel_for_two_names.iron`
prints what a parameter sees after the receiver changed, so a change of
the calling convention fails a test before it makes the rule wrong, and
`test_borrow_tsan` runs it.

**What is never copied.** A value that the calling convention lends
(`iron_type_lent_part`: it is or holds a `nocopy` value, a lock or a
channel; an interface value whose implementor is one does not count,
the compiled call copies the struct around it) is given by address
whatever the parameter says, and a view is the place it is of, so neither starts a copy
(`turn_ref_root`). A pointer argument is the place it was given the
address of; when the function reads the pointee into a parameter of its
own callee, that callee's copy counts.

**A copy of the written element.** The copy a parameter holds of the
element the turns write, or of a part of it, is apart from it only when
every byte of it is in the value: a number, a Bool, and an object, a
fixed array, a bounded vector, a tuple, an optional or an enum made of
those alone, with no `drop` or `copy` block (`turn_type_plain`).
Anything else may share memory with what it was copied from. The
compiled call copies an argument in depth only when its type owns no
list and holds no interface value (`hold_kind` in `hir_to_lir.c`:
`HOLD_COPY` against `HOLD_LENT`), and not for every origin of the
argument (#2430); a value that owns a list is given as its bytes, so
the string, the optional list and the enum payload in a copy of
`rows[0]` are those `rows[0]` owns, and the turn that replaces
`rows[0]` frees them under the others (use after free under
ThreadSanitizer for a string read with `contains`, an optional list, a
map, an enum payload, a tuple, a closure and an interface value; four
runs each). So a use that ends at or under the written element reaches
it, even from a copy, when its type is not plain (`owns` of the use),
and a use that ends above it, a copy of the value around the element
handed whole to a function, reaches it when the type of the element is
not plain (`owns` of the write). So does a use that leaves its copy by
a heap step below the end of the written path. `len()` reads no element
and stays apart. This is on the safe side by intent: what the write
replaces and what the function called reads of its parameter are not
asked, so `self.rows[i].setn(k)` beside `o.name.len()` and a row
handed to a function that reads one number of it are rejected with no
race (#2443). The checked modes reject nearly all of these calls
already (`E0377`: the argument is lent to a call that changes it); of
505 probes this last step rejects, 12 passed `--borrow-check=on`
before.

**Places through calls.** `xs.get(k)` is `xs[k]` with its literal kept,
also in the middle of a place (`rows.get(1).xs`); a slice or `as_view`
of a view is the view with its indexes forgotten (`sliced`), since the
slice renumbers them. No `E0208` is given at a call that already has an
`E0328` inside its span: the two say the same thing and the second names
the fix.

**Recursion.** A function that calls itself with a longer place each
time has a fact for every path. The facts of one pair (the same write and
the same use of one loop) are counted per function: past 8 a new one is
kept by its first four steps, literal indexes kept, and marked `wild`
(it reaches whatever lies below); past 32 by its roots alone. Fewer
things are known apart, never more, and the facts of a function are
bounded. A place has at most 24 steps (`TURN_REF_MAX`), cut the same
way. The facts are spread by a worklist over the call edges
(`TurnEdge`): an edge is placed again only when its callee gained a fact
since (`done`), so a chain of 3000 functions takes 0.35 s where a round
over every call took 23 s.

**The model.** `thread_fuzz.py --twins` writes the trees of `--elements`
with every plain list in a `Slots` object and each parallel loop of
`main` in a function or a method called with the list under two names
(`TWIN_SHAPES`: the receiver and a parameter, the receiver and its list,
two list parameters, a list and its object, through a wrapper, and one
name as the control). It has its own random stream, so no program of
another writing changes. On main it finds the hole in 7 of the first
300 seeds.

**Not closed here**, each accepted before and after, with an issue:
a default build accepts the turns that reach another turn's element
through a closure made before the loop, a second binding of a handle, a
kept pointer or a function value, which the checked modes reject
(#2429); a second name the function makes itself before the loop (a
pointer, a view kept in a `val`: #2329, closed in the section above for
the checked modes, and #2323); an own element of an
array of lists or strings, whose assignment copies the whole array
(#2418). One over-rejection is known: an argument whose type holds a
fixed array or a bounded vector of values that own storage is copied in
depth by the compiled call for some arguments and not for others, and
the rule takes it as shared (#2430). More of the same kind: a copy of
the element that is not plain data, read where the write does not
replace what is read or handed whole to a function that reads only its
plain fields, and an interface value given directly from a list of
them, which the call pins (#2443).

### The turns of a parallel `for` in every build (#2216, #2214, #2301)

The comparison of turns of #1830 was a check of the thread rule, so it was
an error in a function marked `//iron:borrow` or under `--borrow-check`.
`E0208` is an error in every build, and it reads the loop body alone:
the same write one step removed (`add_to(ledger, i)`, `val l = ledger`
then `l.add(i)`, `desk.book.add(i)`, a task the turn starts) was accepted
by a default build and corrupted the heap. The owner's decision on #2216:
the comparison runs for every parallel `for` in every build.

**The door.** The thread pass already runs for every function, whatever
its enforcement; only the reporting differed. `check_turns` reports with
`iron_borrow_violation_always`, as the other errors of every build do, so
`//iron:noborrow` on the function and `--no-borrow-check` are what turn it
off. It runs before `check_captures` (one report per loop, and the one of
every build wins). A task around the loop may already have reported the
same node by a rule of the checked modes (`report_once` is keyed by the
node): `turn_report` then makes that report the error of every build
(`iron_borrow_violation_promote`) instead of saying nothing.

**Only when a turn can hold an object it did not make.** The first two
checks of `check_turns` (an outer handle, an outer `var`) name a binding
every turn holds, and are errors of every build as they stand. The third,
the holder scan, reports a write through a path with no identity
whenever a turn may reach an object of the type, and it cannot tell the
objects a turn made from each other: `var l = shared Ledger()` then
`l.add(i)`, `val b = a`, `d.book` of a `Desk` the turn built, the elements
of a list of new handles and a closure of the turn over its own object
are all rejected in the checked modes and race with nothing. A default
build accepted them, and conventional code is written this way, so the
report is an error of every build only when `turn_reaches_outside` says
the turn can come by an object of the written type that it did not make:

- something the loop captures, or the list it goes over, may hold a
  handle to one (`type_may_hold`: yes for the type itself at any depth,
  for what a lock holds and a channel carries, and for whatever shows
  nothing of what it holds: a function or interface value, a pointer, a
  view, a type parameter);
- the body names a global that may hold one;
- the body calls or names a function that can read one from somewhere
  (`callee_may_bring`: no summary or an incomplete one, a global it
  reads or writes by name that may hold one, globals its summary does
  not name, a guarded global when some guarded global of the program
  may hold one, code that is not Iron outside the standard library's
  runtime), or calls a method of an interface value or of a type
  parameter. A function value a callee runs that is not in view there
  is not a source by itself: the value is one the callee was given (the
  turn made it, or holds it from outside and its type says so) or read
  from a global (in the lists), and what the function does when it runs
  is in the summary of the function that wrote the lambda or named the
  function (#1756). The leak programs (`tests/leaks`, generated, so not
  in the corpus comparison) have such loops: a turn makes a list of
  closures over new objects with a function that counts in an atomic
  global, and runs them through a helper;
- some `drop` or `copy` block of the program can (a block runs with no
  call to show it).

The scan keeps one pair per loop, so it takes the first pair in conflict
whose type has an outside source, and the first pair of all only when
there is none: a write of the turn's own object must not stand in front
of a race between two turns (`parallel_for_unmarked_own_then_outside`;
`--default --parallel --elements` had two such seeds).

Otherwise every object of the type the turn reaches is one it made, no
two turns hold one, and the report stays what it was on main: an error
of the checked modes (`iron_borrow_violation_labeled`), nothing in a
default build. An object made in a turn can only reach another turn
through storage outside the loop, and each such storage is in the list
above with a type that holds the object. A miss here would be a race a
default build accepts and the checked modes reject, as before #2216;
`thread_fuzz.py --default` counts such a program as `MISSED`.
`tests/integration/v4/regressions/parallel_for_own_objects.iron` has the
accepted shapes (run under ThreadSanitizer: no report), with a line in
`rejections.txt` as an over-rejection of the checked modes (#2333);
`parallel_for_unmarked_from_global` and `parallel_for_unmarked_from_capture`
are the same writes with an outside source, rejected by a default build.

The pair of #2215 (`b.xs[i] = c.xs[0]`, two bindings from outside the
loop that may hold one object) is a report of the same scan, and both
bindings are outside sources: an error of every build
(`parallel_for_element_other_handle` with its marker taken out, in
`parallel_turns_every_build.sh`).

**No new over-rejection (#2214).** The checked modes rejected one correct
program more than the default for this reason:
`tests/integration/v4/regressions/parallel_for_static_calls.iron` builds
a value in each turn with `Json.int(i)`, a `static func` named through
its type, and the holder scan did not know the result was new.
`call_makes_new` (used by `fresh_in`) answers for `T.f(...)` with `f` a
`static func` of the type named there and for `f(...)` with `f` a
function of the program: everything the result reaches is made by the
call when the callee has an Iron body and a complete summary, reads and
writes no global (the named lists, the unnamed flags and
`touches_guarded`), leaves no task running, and is given only inert
values (`type_inert`). Such a callee has nothing to reach an older
object through and nowhere to keep one it makes. A callee given a handle
(`thread_static_given_handle`) or one that reads a global
(`thread_static_not_new`) is not one. `rejections.txt` loses its line for
the regression program.

**A loop the statement walk does not come to (#2301).** `E0208` walked
statements from a function's block through `if`, `for`, `while`, `match`
and `in`. A parallel `for` written in a lambda, in the body of a task, in
a `defer` or in the value of a global was never looked at, and since
#1830 `check_turns` leaves a body that writes an outer binding to
`E0208`: such a write was accepted in every mode. `walk_hidden_loops`
(concurrency.c) finds the parallel loops with anything else between them
and the block the statement walk started at and walks each as a
statement.

**A method called on a part of the shared object (#2354).** The
`--default --places --parallel` writing found a loop every mode accepted:

```
for q in range(2) parallel {
    val t = spawn("t") {
        cell.inner.bump()
        return 0
    }
    await t
}
```

`turn_writes_visit` reads `writes_of` and `call_accesses`. `writes_of`
leaves a receiver reached through a handle to its caller
(`mutated_receiver`: it is not the binding's own storage), and
`cell.inner` is not a handle, so `call_accesses` had nothing. The walk
now asks `changed_receiver` itself: a method that is not `readonly` or
`pure`, called on a place inside the object an outer handle shares
(`written_handle`), is a write of that object by every turn; the turn's
own element (`cell.parts[q].bump()`) is not. `Inner.bump(cell.inner)` is
the same call. Built by main, the loop is a ThreadSanitizer report in
each of 3 runs. `parallel_for_task_part_method`, `parallel_for_task_part_static`.

**A task a wrapper leaves running (#2353).** `--wrapped --parallel`
also found a race the checked modes accepted: a task a turn starts and
does not await, in a loop written in a lambda, was followed to the end of
the lambda and not after its call. See "A task a lambda leaves running"
below; the generator no longer excuses it.

**What a default build still does not find.** The other checks of the
thread rule stay those of a borrow-checked function, and three of them
find a race between two turns: a function given a lock that keeps the
handle it takes from the guard after the guard is released (the error is
in the callee), a function the turn calls that writes or reads a global
(`E0380`: the turn's own element `G[i]` of a global list written beside a
call of a function that reads the list is the shape of #2215 one step
removed), and a captured function or interface value whose type hides
what it holds; and a captured `ViewMut` written by the turns is found by
the capture check, also of the checked modes (#2325). Manual 6.9.8 says so. `E0380` for a parallel `for` cannot
simply be made an error of every build: it also rejects `G[i] = i`, which
races with nothing, and a global written by a function under a lock that
is another global.

**The model.** `thread_fuzz.py --default` writes the program with no
marker and checks it with no `--borrow-check`; only a race between two
turns of one loop counts, `gap` is such a race that only a check of the
checked modes finds. `--made` makes each new cell by a function
(`Maker.cell(0)` or `make_cell(0)`), and `--wrapped` writes every
parallel `for` in a lambda called at once or a task awaited at once.
None of the three changes the tree of a seed. The counts are in the pull
request.


### A task a lambda leaves running (#2353)

`run_window` rooted the window of a task at the innermost thread scope
around its spawn, and a lambda is one. A lambda that starts a task and
returns without awaiting it leaves the task running, so everything after
the call of the lambda ran beside the task unchecked: the capture rule,
the captured `var` rule and the objects with no identity all go through
`run_window(w, NULL)`. A named function that does this is `detaches` and
its caller is told at the call; a lambda has no summary.

The window is now found in two steps. First it is run in the innermost
lambda alone, as before. When that finds a use, or the task is over on
every way out of the lambda (`outstanding` is false: awaited, not lost,
not `unended`), that is the answer, so a lambda that awaits its task
costs and behaves as it did. Otherwise the window is run again in the
first body around the spawn that is not a lambda (the function, or the
task the lambda is written in; a parallel `for` is a loop of the body it
stands in, as before), with the lambdas that may run the spawn in `via`
(`via_build`): those the spawn is written in, and, to a fixed point,
every lambda under that body that names the `val` of one of them.

- A lambda of `via` that is the value of a local `val` used only as a
  callee (`lambda_only_called`) runs at its calls: `window_node` hands
  its body to `iron_flow_call_lambda_once` after the call node, so the
  spawn, an `await` inside the lambda and the uses in it are followed
  from the state at the call, and what the body leaves is the state after
  the call. A lambda never called starts nothing.
- Any other lambda of `via` (an argument, a `var`, a list element, a
  returned value, a `val` that is also named otherwise) is run where it
  is written, zero or more times (`IRON_FLOW_CLOSURE_INLINE`): from there
  on its task may be running, and since the spawn is reached again in
  that loop, two of its tasks overlap, which is `E0379` when the task
  writes what it captures. This is why a writer task in a lambda handed
  to `apply(f)` is rejected although `apply` calls it once: nothing in
  the summary of `apply` says how often.
- A task that names the `val` of a lambda of `via` may start the task at
  a time of its own: at that spawn the window becomes active and lost
  (no `await` ends it).
- The call of a `via` lambda is not itself an access of what the lambda
  captured (`window_call_accesses`): the body is followed, and counting
  the call as a use of every captured object rejected a reader task
  started in a loop.

**A parameter of the lambda.** A task that captures a parameter of a
lambda had the identity of that binding, which nothing outside the lambda
names, so `f(cell)` followed by a write of `cell` was accepted, and so
was a write of `cell` inside the lambda before the `await`. `holder_record`
now records such a capture (`lambda_param`: the parameter, a `val`
declared with it by name, a `var` declared with it or assigned it) as an object with no identity, "a parameter of
the lambda around it": any access to an object of its type by the code
around the task while it may run is `E0379`, the rule of "Objects
reached another way". Not closed, and filed: a lambda made by another
function and called with the handle, and a named function that hands its
parameter to a lambda's parameter (its summary has no task fact).

Nothing else changed: `task_unended`, the `renews` and private-object
tests and the summaries are as they were. `once_per` already refused a
lambda between a declaration and the spawn, so a private holder declared
outside the lambda is not private to the lambda's task; before the fix
that only mattered inside the lambda.

**Still rejected though correct (#2561).** A lock given to the lambda as
a parameter and taken by the task under that name, and by the code after
the call under its own. And a task a lambda leaves running that
reaches a new object of each loop turn through a private holder
(`val h = shared Holder(fresh)` in the turn, `h.c.bump()` in the task)
is `E0379` when the next turn makes its holder, where the spawn written
as a statement is accepted: showing that the lambda is called at most
once for each declaration needs a count of its calls (`start(); start()`
in one turn is a race).

**The model.** `thread_fuzz.py --started` writes every task with no
handle in a lambda, in four ways by its number in the program: called at
once, handed by name to `run_it`, written as the argument of `run_it`,
called by a second lambda. The run is unchanged. `started_view` gives the
documented verdict its two differences: a handed lambda's spawn is a
spawn in a loop, and a local named by such a task from outside is not
private. The counts over 6,000 seeds, main's included, are in the pull
request. Fixtures:
`thread_lambda_leaves_task*.iron` (19) and
`thread_lambda_parameter_task_inside.iron`, each accepted before, and
`borrow_accept/thread_lambda_task_near_misses.iron`.


### What the turns of a parallel `for` do to globals, in every build (#2325)

After #2216 a default build compared the turns for what they capture
(`E0379`) and read the body for writes (`E0208`). A global is not a
capture, and `E0208` reads the body and no further, so a turn that ran a
function which wrote a global was accepted by a default build and
rejected by the checked modes (`E0380`): `bump()` with
`func bump() { N = N + 1 }`, and `G[i] = peek()` where `peek` reads the
list whose own element the turn writes (from #2215). Both race on every
run of 100,000 turns.

`E0380` as the checked modes have it could not become an error of every
build: it holds a task to more than two turns can get wrong. It rejects
`G[i] = i` on a global list, a global written under a lock that is
another global (a global is guarded only when its own type is a lock, a
channel or an atomic) and a read of a global that some function writes
at another time. The decision on the issue (the operator's, option 1): a
narrow rule for every build, turn against turn only.

**The rule.** `turn_globals` runs for each parallel `for` that
`check_turns` compares (not when `E0208` is reported in the loop, not
when the turns run one at a time). It reads the body as the task's
reading does, with the same functions (`task_node_globals`,
`check_callee_globals`, `task_function_value`, `check_block_globals`), so
that what is a call for a task is one for a turn: a call by name, a
method, a construction, a `drop` or `copy` block where a value is copied
or ended, a function named as a value, a `val` bound to a function or to
a lambda written outside the loop, whose body is then read as the
turn's. While `Ctx.turn` is set those functions report nothing: they
keep what they find (`turn_found`) and note whether a lock was met
(`TurnPass.ordered`). At the end of the body the findings are errors of
every build (`iron_borrow_violation_always`) when no lock was met, and
are dropped when one was. A finding is one of:

- a function the turn runs writes a global (`written_globals` of its
  summary, which is what it writes itself or through what it calls); a
  lambda bound outside the loop writes one by name;
- such a function reads a global whose own element the turn writes
  (`TurnPass.own`: the globals at the root of a write `G[i] = v` in the
  body with `i` the variable of this loop over a range).

A global the body names itself is left to `E0208`.

**A lock could order the turns.** A default build has no guard rule and
no lock places for functions that are not marked, so the reading does
not ask which lock is held where. Any way to a lock keeps the loop with
the checked modes:

- a global named in the reading (the body, a lambda it follows) whose
  type is not `type_lock_free`: a `Mutex`, an `RWLock`, a `Channel`, an
  atomic, a task handle, or something that holds one at any depth,
  through `shared` and `weak` handles too, or that does not show what it
  holds (a function or interface value, a pointer, a view, a type
  parameter);
- a callee whose summary lists such a global, or has `touches_guarded`,
  `handle_lock`, `runs_unknown`, `unfollowed_call`, globals it does not
  name (`reads_globals`, `writes_globals`) or a global with no
  declaration (a library's);
- a callee that is not in view: no summary, an incomplete one, a
  declared one outside the standard library's runtime (a library's stub,
  a contract: neither carries the inferred facts above), code that is
  not Iron (`iron_borrow_callee_foreign`: an `extern func`, a function
  of a `.iron-stub`, and the standard library's atomic operations on a
  bare handle, `AtomicNative`, over which a compare-and-swap loop is a
  lock that no type shows), a function that calls such code at any depth
  (the new inferred fact `calls_foreign`, joined like `runs_unknown`: a
  C function can take a lock and return with it held; the fact stops at
  the library's own `AtomicInt` and `AtomicBool`, whose type shows the
  atomic wherever two turns could share one, so that an atomic a turn
  makes for itself is not a way to a lock), a function value
  nothing shows the function of, a method of an interface value or of a
  type parameter for which no one target is known;
- a name from outside the loop whose value is not `type_lock_free`: a
  capture, the loop variable (the list the loop goes over), and any
  local of a lambda bound outside the loop. A function value the reading
  follows (`iron_borrow_function_value`: a named function, a lambda with
  a body) is read instead.

A binding declared in the body is the turn's own: a lock a turn makes
orders nothing between two turns, and a lock it was handed came from one
of the sources above.

`type_lock_free` keeps the enums it has entered as it keeps the objects:
an enum that holds itself (`Link(Int, shared Chain)`) would otherwise run
to the depth limit and count as a way to a lock
(`parallel_for_unmarked_global_beside_enum`).

**What a summary counts as a write (#2435).** The findings are read from
`written_globals`, and inference recorded a write of what a receiver is
rooted at for an assignment and for the methods that change the
structure of a growable list only. A `Map` or a `Set` changed where it is
(`put`, `add`, `remove`, `clear`, `take`) and a list changed in place
(`set`, `sort`, `reverse`, `set_unchecked`) recorded nothing, while the
thread rule's own list of writes (`written_place`) had them. So `G.put(x,
x)` in a callee was a read of `G` (rejected in the checked modes through
the program-wide list of written globals, missed by the rule above), and
a method that did `self.m.put(x, x)`, called on a global by a function a
task runs, was accepted in every mode with a race. Both lists are now
one (`iron_borrow_collection_method_changes`), and `scan_call` records
`changes` for the parameter the receiver is rooted at, or the global among
the summary's `changed_globals` (`thread_global_map_in_method`,
`thread_global_list_sorted_in_method`, `parallel_for_unmarked_global_map`;
`thread_fuzz.py --turns` has the map in an object, 44 seeds of 6000
accepted with a race by main in the marked writing). The facts are the thread
rule's own (`changes` on a parameter, `changed_globals` on a summary,
joined and handed up like `writes` and `written_globals`, read in
`borrow_threads.c` only): the operand rule, the loop rules and the lists
of `borrow_structural.c` say what each change of a collection moves, and
`written_globals` in their hands would answer "anything in the global
may have moved" for a `push` to a bounded vector that keeps every
element where it is (`borrow_accept/for_unpinned_near_misses`). A callee that
takes a writable view of a global list, or calls `spare`, `commit` or
`free` on it (#2323), is in the same list of methods, so three fixtures
of that change now read "which writes the global `slots`" where the
callee was reported as a reader of a global written elsewhere. They are
inferred only: a library stub does not carry them, so a function of a
library that changes a collection of a global of the library in place
is not seen through its stub, as before.

**The cache.** The result of a function with a parallel `for` now also
depends on whether a global its callees name may hold a lock and on
`calls_foreign` of a callee. The first is in the callee's own key
(the types of the expressions it names) and a caller's key holds its
callees' keys; the second is in `summary_sig`.
`borrow_cache_stale.sh` has the three edits (a field of a global's
object stops being a lock, a function two calls down stops taking a lock
or calling C).

**Rejects only what the checked modes reject.** The two findings are
reports the task's reading makes in a marked function: a callee that
writes a global, and a write of a global by the body (`G[i] = v` is one
for `report_global`). A default build gains no other rejection; the
three race-free shapes of the issue stay accepted by it
(`tests/integration/v4/regressions/parallel_for_globals_ordered.iron`,
clean under ThreadSanitizer, with a line in `rejections.txt` as an
over-rejection of the checked modes).

**One report per global.** The reading at the loop runs before the
task's reading of the body. A finding marks its global in `c->reported`,
so the task's reading reports nothing more for it, and in
`c->turn_reported`, so a second loop does not repeat it. In the checked
modes the report of a loop whose turn writes its own element and calls a
reader is now the one about the reader (`calls peek, which reads the
global G, and every turn writes its own element of G`) where it was the
write (`writes the global G without a lock`). The reading keeps its own
`bound_done`, `called_idents` and `seen_idents`: the task's reading that
follows must find the lambdas unread.

**Not exact.** `set(i)` with `func set(i: Int) { G[i] = i }` races with
nothing and is rejected, and so is `G[i] = n()` where `n` reads only
`G.len()`: a summary lists a global as written or read and no more. Both
are rejected by the checked modes as well. In the other direction a loop
that a lock could order is accepted by a default build whether or not
the lock is held around the write (`thread_fuzz.py --default --turns`
counts these as `gap`): mark the function `//iron:borrow`.

**The model.** `thread_fuzz.py --turns` (with `--parallel`) declares a
`var` that holds an `Int`, a `shared Cell`, a list and a lock as globals
and has the turns use them through a function, a function that calls it,
a function value, a function given by name, a `drop` block, by name,
under the lock (taken by the function or by the turn), and as the turn's
own element beside functions that read or write the list; a task of a
turn may make the use. `thread_model.py` runs the program (`turn_view`)
and states the rule of a default build (`turn_default_verdict`,
`turn_ordered`). With `--default` a rejection (`E0380`) of a program
whose turns do not race and that the rule accepts is `NARROW`, a failure
like `MISSED`.

### Two names of one list across a call (#1765)

B3 knows one list by its name: a binding and a path of fields. Inside one
function two names with different roots are two lists, and that is right
for locals and for two globals. It is not right for the roots a function
is given: its receiver, a `var` or pointer parameter, the object behind a
handle parameter. `for x in self.list { wipe() }` with `wipe` replacing
`g.list` of a global `g` holds `self.list` and changes `g.list`, and with
`g.walk()` they are one list. Nothing in `walk` is wrong for any other
receiver, so the fact belongs to the call. Ten forms were accepted in every
mode and stopped at the trap of the list: the receiver is the global, a
field of it, or the object behind a global handle; the `var` argument is
the global; the handle given is the global's; the loop is over the global
and the change is through the receiver; the receiver is also the `var`
argument (`l.walk(l)`, which E0328 does not cover: it compares arguments);
one handle is given for two handle parameters; and each of these through
functions that hand the place on.

**The fact.** A *clash* of a function (`Clash`, `clashes_of` in
`borrow_structural.c`) is a list it holds, in a `for` loop or as an element
lent to a call, under one root its caller can name, and a change it makes
meanwhile under another. The roots are those of an effect (`effect_root`):
the receiver, a parameter given by address or as a handle, a global. Two
globals never clash, and a parameter given by value is not a root: it is
lent, and the operand rule answers at the call (`g` is lent to this call).
The clashes are read by the walk of the rule itself, run on the callee with
nothing reported (`Structural.collect`, `compute_clashes`), so a hold is
exactly what the rule holds in that function: its own loops, the elements
its calls borrow, the lists a callee iterates while it runs a lambda or a
function the function gives it, a callee's loops over a global. Wherever
the rule compares a change with the holds in force (`changed`,
`call_restructures`, `block_changes`, `function_value_restructures`), a
hold with another root is a clash (`note_clashes`). Code in a lambda or a
task that runs at a time the rule does not follow gives none, as it gives
no effect.

**At a call** (`call_clashes`, first thing in `call_restructures`, for a
function, a method and an `init`) each clash of the callee is placed
through the arguments, both sides, as an effect is (`effect_place`). When
the two places have one root in the caller the question is the rule's
usual one (`effect_hits`): the change is of the held list, or of a place
that contains it, and the call is E0377; or it is not, and nothing is
said. When they still have two roots that the caller's own callers can
name, it is a clash of the caller, with the loop and the cause it had; so
the fact reaches the call that makes the two names one, however many
functions hand the place on. Functions that call each other are computed
as effects are, callees first and again until no list changes.

```
error[E0377]: cannot call `G.walk` here: it changes list `g.list` while its own `for` loop over it is running
```

A call that already has E0328 or E0330 at one of its arguments gets no
second report (`f(g, g)` for two `var` parameters).

**The clashes of a call through an interface (#2473).** The signature of
an interface method has no body, and had no clashes: `xs[i].sweep()` on a
list of interface values, with a `sweep` that loops over `xs` and changes
its receiver in the round, was accepted in every mode where the same call
on a list of objects is E0377. The signature now has the clashes of every
method that implements it (`signature_clashes`): which one a call runs is
not known where the call is written, as for what such a call changes (the
operand rule) and what it reaches (the thread rule). A root that is a
parameter is the same parameter of the signature, and the receiver is the
receiver; the clash is then placed at the call like any other, and handed
on by a function that makes the call on its own parameters. The methods
are edges of the signature in the scan (`clash_scan`), so they are
computed first and a cycle through an interface settles as any other.

```
error[E0377]: cannot call `sweep` here: it replaces a part of an element of list `xs` while its own `for` loop over it is running
```

Not handed on: a clash about a function the method is given
(`Clash.runs`, `Clash.gives`); the parameter of a signature is not
followed to what each implementor does with it. An implementor in a
library is read from its stub, which has no clashes (#1770). What a call
through an interface *changes* under a loop of the caller is still the
B3 row of "Not followed": that is the list of changes of the signature,
not its clashes.

**Cost.** Most calls cannot give a callee one place under two names, and
for those the clashes of the callee are never asked for (`call_may_clash`):
a clash is reported only when an argument or the receiver is rooted at a
global, or two of them are rooted alike, and it is handed on only when one
is rooted at something the caller's callers can name. A function reached
through such calls is first scanned (`clash_scan`: one pass over the tree
that reads node kinds, and the callee of those calls alone), and walked as
the rule walks it only when its body has something that can hold a list (a
`for`, an element, a lambda, a function given as an argument) or a callee
handed it a clash. The first version asked every callee and read the two
facts off the effect walk, which computed the effects of everything
reachable: `frontend/data.iron` of `test_ml_check_budget` went from 299.8
to 308.0 million instructions; with the scan it takes 299.2 (the same
build of main measured beside it: 299.8, against a budget of 300).

**The cache.** `iron_borrow_structural_effects_hash` mixes the clashes of
the callee (`clashes_hash`: roots, paths, the loop and the cause a report
quotes), so a callee that gains or loses one gives its callers another key.

**Tests.** `tests/compile_fail/borrow/structural_clash_*.iron` (15, one for
each form above and for each place the walk notes a clash: a direct change,
a callee's effect, a `drop` block, a lambda the callee runs, a named
function given to a callee, a lent element, a map), and
`borrow_accept/structural_clash_near_misses.iron` (the same functions
called with two different places, which runs clean under valgrind).
`prog_fuzz.py borrow` has the area `clash` (drawn only when
`PF_BORROW_AREAS` names it; `prog_fuzz_borrow_clash` runs it): six pairs of
names, the change written in the loop, in a callee or in a lambda, zero to
two functions that hand the place on, and three near misses that must be
accepted (the call gives two places, the other list is changed, the change
comes after the loop).

Not closed, each as before this change:

- a callee without a body has no clashes. A function of a library stub
  that loops over a list of its `var` parameter, or behind a handle it is
  given, and changes it through a `pub` global of the library is accepted
  when a consumer gives it that global, and rejected with the library's
  source: the stub states what the function changes (`//iron:changes`) and
  not what it holds meanwhile (#1770; the same kind of fact as
  #1760). A method called on the global is rejected on both sides: through
  the stub the operand rule takes the receiver of a bodiless method as
  lent;
- a second handle of unknown identity: two handles read out of fields
  (#1731 is the same fact for the thread rule). A `val` copy of a global
  handle is followed since #1769: see "A local copy of a global handle";
- a function value held by a local and called in the loop (#1763), and a
  list reached through an element of a list (#1764).
### A local copy of a global handle (#1769)

`place_of` followed `val r2 = r` to `r` when `r` was a local `val` or a
parameter that is never assigned, and a local copy of a global `val`. A
copy of a global `var` (`val k = h`) and a global `val` that copies a
global `val` were roots of their own, so a loop over `k.list` held a list
that a change of `h.list` was not a change of: accepted in every mode and
stopped at the trap of the list, with the change in the loop, in a callee,
in a lambda, with the loop over the global and the change through the
copy, and with `walk(k)` for a function that loops over the list behind
its parameter and changes it through `h` (the clash of #1765 was asked
for only when an argument was rooted at a global).

**A global `val`.** Two `val`s name one object for good: the copy is
followed whether it is a local or a global. Nothing to decide.

**A global `var`.** The copy names the global's object until the global
is assigned. One answer is given for each declaration
(`global_copy_followed`), so that every mention of `k` has one root: a
hold under one root and a change under the other would lose reports the
rule made before. The copy is followed when no assignment of `h` may run
while `k` is in use, read from the function itself:

- `k` is used only in the statements after its declaration in its block.
  None of them may assign `h`
  (`iron_borrow_operand_may_assign_global`, which asks the list of
  changes of the operand rule for each node: an assignment of `h`, `h`
  given to a `var` parameter or to a function value, a callee whose
  changes name `h` as a whole, a `drop` or `copy` block that may run
  there, and anything the list cannot name: a function value that is
  run, `globals(w)` without a name, a library stub that says `all`).
  Every statement is taken to run, the bodies of lambdas included, and a
  lambda bound to a `val` is read where its name is mentioned;
- no lambda, task, parallel loop or `defer` among them mentions `k` or a
  `val` that copies it: such code may run after the block is left;
- none of them awaits a task or takes a task's result: the task may have
  assigned `h` meanwhile.

A copy that fails is a root of its own, as before. A copy that is
followed is the global's object wherever it is used, so nothing that is
right to run is rejected: `val k = h; h = shared G(); for x in k.list {
hw() }` and the same with the assignment in a callee, through a `var`
parameter, in a lambda or through a `val` bound to a function are
accepted and run to their end (`structural_global_copy_near_misses`).
What another thread assigns without the block waiting for it is not
counted: a program that copies the global while another thread assigns
it stops at the trap on some runs, and the rejection is right for those.

**Order of the facts.** What a callee changes is computed by the same
passes that compute its effects (`effects_of`), and the answer for a copy
in a function of the batch depends on the changes of its callees. So the
passes leave every copy alone (`g_copy_pending`); the list of changes
does not depend on the answer (`path_of` of the operand rule does not
follow copies), so it stands when they end, and when a copy was met the
effects are computed again with the answers until none changes. A
followed copy only adds effects (a local root gives none), so this ends.
The index of copies by block (`g_copy_sites`) is built on the first copy
of a global `var` handle a program shows: a program without one pays
nothing.

**Tests.** `tests/compile_fail/borrow/structural_global_copy_*.iron` (10)
and `structural_global_val_copy.iron`: each accepted by main under
`--borrow-check=strict` and stopped at the trap when built with it.
`borrow_accept/structural_global_copy_near_misses.iron` (ten functions,
valgrind clean). `prog_fuzz.py borrow` has the area `hcopy` (drawn only
when `PF_BORROW_AREAS` names it; `prog_fuzz_borrow_hcopy` runs seeds 1 to
150).

**Not closed**, each stored in `tests/integration/v4/regressions/` and
listed in `elide_parity_known.txt`:

- the global is assigned later in the block (`val k = h; for x in k.list
  { hw() }; h = shared G()`): following the copy up to the assignment
  needs the order of statements, which the rule's places do not have
  (`for_global_copy_assigned_later`);
- a lambda mentions the copy (`for_global_copy_named_in_lambda`): one that
  the callee runs before it returns could be read as code of the block;
- the function runs a function it is given under the loop
  (`for_global_copy_function_parameter`): what the caller's function
  assigns is not known in the callee, and the callee's loop is a fact
  about the callee (`global_loops_during`);
- a global `val` that copies a global `var`, which lives as long as the
  program;
- a handle read out of a field of a global (`val k = holder.h`,
  `for_handle_from_global_field`): a path through a handle in a field is
  no place, so neither name is followed. This is the question of #1731
  (a second holder of a handle read out of a global) and is the owner's.

### A list inside an element (#1764)

A place of B3 was a binding followed by fields (`place_of`), and an
expression with an index had none. So `for x in gs[0].list` started no
hold, `gs[0].list = []` was no change, and a function that did either had
no effect to hand to its callers: the loop ran while `gs = []`, `gs.pop()`,
`gs[0] = In()` or `gs[0].list.clear()` freed the buffer it was pinned on,
directly, in a callee or in a closure, for a global, a local and a field,
and the program stopped at the run-time check.

**The place.** A path now has element steps (`ELEMENT`, printed `[..]`):
`xs[i]` and `xs.get(i)` on a list or an array of fixed size whose type is
written at that step, and the variable of a `for` loop over such a list
(`loop_variable_place`: `g.list` in `for g in gs` is `gs[..].list`; not for
elements that are handles or optional, where the old root, the variable, is
kept). The index is not part of the place. Two elements of one list are one
place, because a loop variable is some element, and because an index names
another element after an `insert`, a `remove`, a sort or any function that
moves elements, none of which B3 tracks. Telling `xs[0]` from `xs[1]` by
their literals was measured against that and not done: it would need a
fact "the elements of `xs` were not moved under the hold" that no effect
carries.

**The hold.** A hold on `gs[..].list` is hit, as before, by a change of
that place and by an assignment of any place it is under (`gs`, `gs[..]`,
`gs[..].list`: `is_prefix`). New: a change that may end an element of a
list it is reached through (`holds_element_to`, `Effect.shrinks`): `pop`,
`remove`, `clear`, `take`, or the `restructures` fact of a summary, which
does not say which. `push` and `insert` on the outer list are no hit: the
loop copied the header of the inner list and pinned its buffer, which a
move of the header does not touch (measured: 100 pushes past the capacity
of `gs` under the loop, valgrind clean). A loop over `gs` itself holds `gs`
as before; since #1538 `gs[0].list = []` under it is an element changed
under the loop that reads it (its own section below).

**A lent element.** `f(gb[0].cells[0])` held `gb` only, as the outermost
list an index is applied to. It now holds every list on the way
(`element_lists`: `gb` and `gb[..].cells`), so a callee that replaces
`gb[0].cells` is reported.

**A callee's loop.** A function's loop over a global reached through an
element is a global loop like any other (`global_loop_of` reads the same
place). A method's loop over a list under its receiver was known for
`self.f` only, and only for the first such loop around the call of the
function given: `self_iterated_during` now returns every enclosing loop
whose iterable is a place under `self` (`self.rows[0]`, `self.bag.items`,
`r` in a loop over `self.rows`), and `self_loop_place` writes it under the
receiver in the caller, for a lambda, for a function given by name, and,
when the receiver is a global, for a method that hands the function on. This closes two holes that have
no element in them and were open on main: the second of two nested loops
over fields of the receiver (`structural_method_second_loop`) and a loop
over a list two fields away (`structural_method_loop_deep_path`).

**Tests.** Rejected, each accepted by main in strict mode and stopped at
the run-time check when built with it: `structural_element_path_*` (14:
replaced, by a callee, a row, a loop variable, an element removed, popped
by a callee, the inner list cleared, the element assigned, an array of
fixed size, `get`, a local changed by a closure, a lent element, a
callee's loop, a method's loop), `structural_method_second_loop`,
`structural_method_loop_deep_path`, and `structural_element_path_clash`
(the two rules together: main with #1765 in it accepts it). Accepted and run:
`structural_element_path_near_misses` (the outer list grows, another list,
after the loop, a copy, a number written, a callee's and a method's loop
whose function grows the outer list). `prog_fuzz.py borrow` has the area
`elempath` (drawn only when `PF_BORROW_AREAS` names it;
`prog_fuzz_borrow_elempath` runs seeds 1 to 150). Seeds 1 to 1500: main
accepts 658 programs that stop at the run-time check; this change accepts
none of them, and both accept the same 696 near misses, which run to
their end. Three fixtures of the trap corpus listed as `checker-gap` are
now E0377 (`for_iface_list_nested_cleared`, `for_iface_list_get_cleared`,
`for_lent_map_list_cleared_panics`); the first two leave
`elide_parity_known.txt`.

**Rejected and right to run.** `for s in xss[0] { xss[1].clear() }`
(`for_iface_list_pin_ok.iron`, class `over-rejection` in
`rejections.txt`): the only program of the corpus that the rule newly
rejects and that is correct.

**Not closed.** A loop over a list or a map that `Map.get` lends
(`for s in m.get(k) { m.remove(k) }`, with values that are lent and not
copied): a map's `put` replaces a value and is no change in B3's sense, so
the hold would need a fact of its own (#1775).

**With the rule for two names of one list (#1765).** A clash carries the
change as an effect, with the same paths and the `shrinks` fact, so a
function that loops over `p.ins[0].list` and pops `go.ins` is reported at
`drain(go)` (`structural_element_path_clash`), and one that only grows
`go.ins` is not.

### Operands in use (#1522)

`borrow_operands.c`, run after the structural rule on the same effect
table. The fact behind it is in the generated C, not in a rule that
existed before: an operand that names a place is loaded without a copy or
a retain (a string pointer, a list header by value, a shallow copy of an
object, a handle, or the address of an element), every operand is
evaluated before the operation runs, and nothing keeps the first alive
while the second runs. `width(xs[0], drain(xs))` hands `width` a string
that `drain` freed. It was accepted in every mode, `strict` included, and
valgrind reports the read. The forms: arguments of a function, a method
and an `init` construction, the receiver of a method against its
arguments, both sides of `+`, `==` and `<`, the parts of an interpolation,
`xs[f(xs)]`, `m.get_or(k, f())`, `xs.get(i)`, `xs[0] += f(xs)`, an
element given to a `var` parameter, an element as the receiver of a method
that changes it, a `shared` handle read out of a field that a sibling
replaces, an optional, a global, a field, a call of a local closure.

What is not affected, because the value is copied or retained when it is
read: a positional construction, a list, tuple and enum literal, and what
`push`, `insert` and `put` store. A receiver given by address whose path
has no element, optional or handle step is not affected either
(`p.bump(f(p))`, `xs.push(f(xs))`): the callee sees the place as the later
operand left it.

**A place lent while a given function runs (#1534).** The callee check
above compares what a call's own callee changes with the operands the call
lends. It did not see `s.run(func() { s.items = [..] })` where `run(f)`
does `after(self.items, f)`: in `main` the call lends nothing that is
changed, and in `run` the function is a parameter. The list of changes of
a function now carries the missing fact as an entry of its own,
`IRON_OPW_LENDS`: "while the function given for parameter `index` runs, a
call of mine holds the place `base` + steps, by value or by address".

- *Written* by `lend_visit`, for every call in the body of a function
  that has a parameter of function type. The call's holds are computed as
  the checker computes them (`call_operands`, `call_holds`, the same code
  `check_call_in` runs). For each argument that is the function's own
  parameter (itself, through a `val`, or run by a lambda written in the
  argument or kept in a `val`), every hold that a function from outside
  could reach is an entry: a place under `self`, a `var` parameter, a
  global, or behind a pointer or a handle. The same when the parameter is
  the function that is called and is given the place (`f(self.items)`).
  A private local, a parameter
  passed by value and a `val` global are not. Whether the callee runs the
  function is not asked, as for a lambda written at a call. The place keeps
  its root where the caller knows it (`lend_place`: the receiver, a global,
  a parameter, one passed by value included when the place is behind the
  handle it holds), so that the caller compares `s.items` with `s.other` by
  path and not by type; only a place behind a handle that a local holds is
  named by the type behind the handle. A callee's own `lends` entries are
  placed through the call (`lend_hold`) and written again for the caller
  when the function they wait for is the caller's parameter, so the fact
  passes through any number of calls and through an interface signature
  (the union of its implementations). When the callee was given a variable
  (the caller's parameter, `self`, a global) the entry keeps the callee's
  steps under that variable. When it was given a part of a value
  (`visit(n.kids[i], f)`) the entry is written by type: the callee's steps
  of some value of the part's type (`Hold.part_of`). Placing them under
  the part's path would add steps at each pass for a function that calls
  itself (`n.kids[..].kids[..]`) until the path is cut and the entry
  becomes "any place", which rejected a plain walk of a tree with a
  collecting closure. So an entry never grows, and the passes of
  `borrow_structural.c` end; more than 16 entries, a path deeper than the
  8 steps kept, a step whose type is not known, and a lambda too deep to
  read become "any place" (`base` `IRON_OPW_ALL`), which meets every
  change made through a reference.
- *The passes end.* `writes_stable` and `effects_stable` compared two
  lists entry by entry in order. A function that calls itself with two
  parameters exchanged lists `runs(1) runs(2)` in one pass and
  `runs(2) runs(1)` in the next, and with two `var` parameters the effects
  `b`, `a` and then `a`, `b`: `ironc check` did not end on such a program
  once something asked for the list, before this change and without any
  `lends` entry (`borrow_accept/effects_parameters_exchanged`, which did
  not end in any mode). The lists are compared as sets.
- *Asked only where a function is given.* `check_lends` reads the callee's
  list, which computes it; a call none of whose arguments can carry a
  function (`carry_function`: a function type, a type that is not known, or
  a lambda written in the argument) does not ask.
- *Not a `for` loop.* A callee that runs its parameter in the body of a
  `for` loop over a place of its receiver holds that place as a loop does,
  not as a call does: the loop rule lets the function push to the list
  around the one that is iterated (`each` in
  `borrow_accept/structural_element_path_near_misses`), which a call that
  is lent the inner list does not. An entry would need the loop's own
  comparison; none is written, the loop stays with B3 ("callback
  invocation through an unknown function value") and the pin stops the
  program.
- *Not the views of a `match`.* The `val` rule below is the operand
  rule's. The view rule reports a change it is sure of and leaves the rest
  to the pin; it reads the same lists and is kept out (`g_view_walk`).
- *Read* by `check_lends` at every call whose callee has such an entry:
  the place becomes a hold of the call (`Hold.lender`), and the changes of
  the function given are compared with it by the code that compares a
  lambda with an operand (`later_sink`, `change_hits`): the body of a
  lambda written at the call or kept in a `val`, the list of a function
  given by name. A function value of any other origin counts as a change
  of a global and of a shared local only, as it does for an operand.
- The same `val` rule now holds for the operands of the call itself:
  `after(h.items, cb)` with `val cb = func() { h.items = [..] }` was
  accepted, and is the same lambda as one written at the call. It holds
  too where such a `val` is given to a callee that runs its parameter
  (`callee_changes`: `apply(cb)` inside a lambda given to the call).
- *Not followed:* the parameter after it went through a `var`, a list, a
  field, the result of a function or the parameter of a lambda kept in a
  `val`. The callee then runs "a function value" and the caller is not
  told; pinned in `tests/integration/borrow_operand_gaps/parameter_*`.
  Rejecting there means taking every function value in a function that
  has a function parameter for that parameter, which is part of the
  question left open on #1522.
- *Rejected and correct:* `s.run(f)` where `f` is a parameter of the
  function that makes the call and `s` is a local that a closure shares:
  `f` is a function value, and a function value counts as reaching every
  shared local, as it does for an operand.
- *In a stub* the entries are written after the changes
  (`lends(N)PLACE`, `lends_address(N)PLACE`, format 8) and after `all`. A
  stub of format 7 or older, and a list that cannot be read, lend any
  place while any function they are given runs.

Fixtures: `compile_fail/borrow/operand_lent_*` (17, two of them the former
gap fixtures), `operand_callee_lambda_kept_in_val`,
`operand_callee_val_lambda_given_on`,
`borrow_accept/operand_lent_near_misses` (10 near misses) and
`operand_lent_recursion` (a tree walk, exchanged parameters), the cases
`lent_*` of `stub_changes.sh`, and the area `operandlent` of
`prog_fuzz.py borrow` (the test `prog_fuzz_borrow_operands_lent`), whose
model draws where the place is (receiver, handle parameter, `var`
parameter, through a second function, given to the parameter itself), how
the parameter reaches the inner call (itself, through a method, a lambda,
a `val`, `forEach`, a helper, recursion), how the caller
gives the function, and six near misses.

**Kept in generated code (owner decision on #1522, 2026-12-14).** The rule
rejects where the checker runs. Where it does not, and where the rule
misses the change (see "Not followed"), the generated code keeps the
operand for the operation: `hir_to_lir.c`, "Operands in use". The keep is
decided from the source of the operation alone and does not depend on the
mode, so a function marked `//iron:borrow` gets the same code.

| What | How | Where |
|---|---|---|
| a `String`, a function value, an object, tuple, optional or enum that may be copied implicitly | the copy of a `val` binding into a slot (`__held`, the `$copy` glue: a retain for each counted part), dropped after the operation with the owned temporaries of the call | `note_operand`, `HOLD_COPY` |
| a `shared` / `weak` handle | a retain, released after the operation | `HOLD_RC` |
| a list | `$hold_pin` / `$hold_unpin`: the pin of a `for` loop (`iron_list_iter_pin` on `items`, or on `_tracked` for a list of interface values) under a name of its own, so that `--elide-checks` does not remove it with the loop pins | `HOLD_PIN` |
| a map | `__hash.pin` and the unpin of its token, as for a value a getter lends | `HOLD_MAP` |
| an interface value, an optional one (#2023); an enum whose copy is not a retain (a recursive payload, a list payload), read from a place outside the elements of a list (#2050) | the place is held, not the value: `$match_hold(place, key)` where the operand is read and `$match_unhold(key)` with the temporaries of the operation, the hold of a match subject (#1994, "The subject of a match held in generated code"). `Iron_<Iface>_drop` (`<Enum>_free` for an enum) parks the value it is asked to release at a held address, and the end of the hold drops what was parked. No copy is made, so nothing of the value runs (`copy` block) and a recursive enum is not cloned. What an interface value owns is kept with the hold (#2032): counted parts are retained and buffers are pinned (`Iron_<Iface>_lent_pin` / `_lent_unpin`, see "What a lent interface value owns") | `HOLD_PLACE` |
| any other value that owns memory and is not copied for a call (#2027): an object, tuple, optional, enum or fixed array that owns a list, a map or a set or holds an interface value; a set; an optional list, map or set; an enum of that kind read from an element of a list; and, for the callee's sake only, a value whose copy would run a `copy` block or whose drop a `drop` block | what the value owns is kept, not the value: the bytes the operation is given are stored in a slot (`__lent`) and `$lent_pin(slot)` retains every counted part and pins every buffer from them; `$lent_unpin(slot)` lets the same parts go with the temporaries of the operation. The walk is the one an interface value gets with its hold (`emit_lent_value`, see "What a value that is not copied owns") | `HOLD_LENT` |

The sites: the arguments of a call and of a method call, the receiver of a
method that is given the value (a handle whatever the method), a callee
that is a function value read from a place, the arguments of an intrinsic,
the key of a map or set lookup, the receiver and the lent arguments of a
reading list method, the parts of an interpolation, the left operand of an
operator, the list of a subscript.

**An operand given by address (#2008).** A `var` argument, the receiver of
a method that changes it, the receiver of a built-in method of a list, a
map, a set, a lock or a channel, and an argument lent to a parameter that
takes no copy (`lent_parameter`) are given to the callee as the address of
the place. There is no value to keep. The address is rendered at the call
(`emit_place_addr`) from the values read when the operand was evaluated:
the header of each list the place is an element of, each `shared` handle
it is reached through. `hold_address_operand` walks those values
(`GET_INDEX`, `GET_FIELD`, an unwrap) down from the place and

- pins each list that is not a fixed array (`$hold_pin`) from the moment
  the operand is evaluated until the later operands have run; the unpin is
  emitted before the call, where the emitter's own pin for the call takes
  over (#543), so what the callee may do to the list is unchanged. A later
  operand that replaces, grows, clears or frees such a list stops the
  program with the message of a `for` loop
  (`operand_kept/stopped_address_*`);
- retains each handle and releases it after the call: the callee writes to
  the object that was named when the operand was evaluated, as a receiver
  that is a handle is kept (`kept_address_operands`).

It is taken only where a later operand runs code (`operand_scan`) and,
for a place private to the function (`place_is_private`), names its
binding: the two facts of the list below. The second fact is asked again
for each list and each handle on the way (`later_operand_frees`), from the
source expression that goes down in step with the values: a handle that is
a binding of the function (`h.items.push(f())` with `h` a `val` or a
parameter) is not retained when no later operand that runs code names `h`
(`quiet_address_handle_local` in `operand_kept_cost.iron`). Where the
source and the values do not go down in step, the list or the handle is
kept. A handle that is itself the
receiver of a built-in method (a `shared` map, lock or channel read from an
element) is an operand given by value and is retained by `note_operand`.
A place behind a handle that an expression made for the statement
(`same(h).items[0].bump(..)`) starts at a slot that holds the handle
(`place_handle_begin`, #2029) and is kept like one that starts at a
binding: the list is pinned, and the handle is released at the end of the
statement. Not covered: a place in a `heap` or arena list bound to a name,
whose handle carries a generation that the call checks.

**A pointer argument (#2791, #2767).** An element given to a `*T` or
`?*T` parameter (`two(xs[0], n)`) is an operand given by address as well:
the pointer is made where the argument is written (`IRON_LIR_ADDR_OF`,
from the header of the list read there), and the emitter's pin for the
call (#543) starts at the call. Nothing held the list in between, so a
later argument that grew, cleared, replaced or emptied it left the callee
a pointer into a freed buffer, in a default build, without a stop (the
checker reports E0377 where it runs). `hold_pointer_operand` gives the
place the pointer is taken of to the same walk (`hold_address_place`), at
the two sites that lower arguments. The two facts above decide whether
anything is taken, so a call whose later arguments run no code, or name
no binding of a private list, has only the pin it had
(`quiet_address_pointer_*` in `operand_kept_cost.iron`).
`tests/integration/pointer_operand_held/matrix.py` writes the places by
the callees by the later arguments.

A callee that is an expression other than a name or a field
(`pick()(xs[0], 1)`, `fs[next()](xs[0], 1)`, `o.pick()(xs[0], 1)`) is
lowered after the arguments, and nothing counted it among the operands
(#2767): it is now the last one (`ops[op_count - 1]`), so what it runs is
a later operand for every argument before it. Arguments given by value
were kept already, since a call of a function value runs code not seen at
the call; the pointer and the lent argument were not (a function type
has no `var` parameter).
`operand_kept/stopped_address_pointer_callee_*` (the result of a call, of
a method, an element of a list of functions whose index makes the change)
and `stopped_address_lent_callee_call` (a `nocopy` element) stop at the
pin after printing "before", and read freed memory before. The checker
accepts the three pointer programs in every mode (#2807).
`kept_address_pointer_operands` goes on running: the handle on the way
replaced by a later argument or by the callee expression (the callee
reads the object named first), another element assigned, the list grown
before the pointer is made and again after the call, a private list.
As for a receiver, every list on the way is pinned, so a later argument
that grows the outer list of `xss[0][1]` stops as well although the inner
buffer stays where it is, and an element of a list of interface values is
held the same way. An element of a bounded vector does not move and has
no such hold: its index is checked again when the call is made, and the
call pins it ("An element of a bounded vector given by address", #2483).
Not held: the
value of a null-checked optional place given to a pointer parameter
(#2806), and an element reached through a view, which carries no list to
pin (#2821). `prog_fuzz.py borrow` with `PF_BORROW_AREAS=operand` draws
the form (`pointer`: the element of a local or a global list given to a
`*String` parameter, with the near misses of the call form; an element
replaced where it lies is read through the pointer and is no break),
from a copy of the stream.

**The value of an optional place given by address (#2336).** A null
check narrows a `var` parameter of type `T?` and a path of fields, and a
method that changes its receiver, or a `var` parameter, is then given the
address of the value inside the optional (`&place.value`,
`emit_place_addr`). The narrowing rules end the check where other code
runs between the check and the use (#2097, #2219); here the call is the
use. A callee that reaches the place under another name and leaves it
null (`gp = null` for a `var` parameter whose argument is the global, a
field cleared through a second handle, the object the field belongs to
replaced, `take()`) went on with the bytes of no value: a count of 0, a
null handle, a null function value (accepted in every mode; clang folded
one such program to the branch that was not taken). A place that is not
optional has no such state: a callee that replaces it reads the new
value where it is, and that stays so.

There is no value to keep (the callee changes the place), so the place is
pinned and leaving it null stops the program:

- `mark_optional_pins` (`lir_optimize.c`, with the other receiver pins)
  sets `call.pin_opt_mask` for each operand given by address that reaches
  its storage through the value of an optional
  (`iron_lir_optional_place_below`: down from the operand through fields
  of objects and tuples held by value and elements of fixed and bounded
  arrays; not through a handle, a pointer, an element of a list that
  grows or an interface value read as its implementor, behind which the
  bytes are not the optional's). Not for a place in a local slot nothing
  else reaches (`opt_slot_private`: not a global, a `var` parameter, a
  view of a match arm, a closure's cell, a slot whose address is taken
  or that a call it is given to by address may return a pointer or a view
  to, as `Ptr.of` does), unless the same call is given that local by
  address in another operand (`d.q.go(d)`: the callee has the place under
  another name),
  and not where the callee leaves no place null. Not for a receiver that
  is a handle either (`self.q.h.inc()` with `h` a `shared H`): the method
  is given the handle, which the call retains, and no address in the place
  (`optional_pin/kept_handle_receiver`; a handle given as a `var` argument
  is the address of the place and is pinned).
- "Leaves no place null" is `iron_lir_null_change_compute`
  (`shared_change.c`): the table of #2007 with one more change counted, a
  store outside the function's own locals of a value whose bytes may hold
  an optional (`iron_type_stores_optional`), whether or not it owns
  memory. Every other way to clear a flag is a change in that table
  already (a function value, a method reached through an interface, a
  function without a body, `take()`).
- `emit_c.c` writes `iron_opt_pin(&place.has_value)` before the call and
  `iron_opt_unpin` after it, for the optional nearest the operand and
  for each optional that one lies in. A flag that is clear when it is
  pinned stops the program there (an operand that ran after the place
  was read left it null).
- A pinned flag is set, so a pinned flag that is clear is a place left
  null under its call. `IRON_OPT_PIN_CHECK()` (one load of the thread-local
  `iron_opt_pin_count` when nothing is pinned) follows every instruction
  that can clear one (`emit_may_null_optional`): a `STORE`, `SET_FIELD`,
  `SET_INDEX` or `PTR_STORE` of a value whose type stores an optional,
  an interface value or an enum with payloads (which may put another
  variant over the object a call runs in), anywhere but in the object an
  `init` is making or a local slot marked `alloca.opt_private`; and a
  call of a function without a body (the runtime's `reverse`, an element
  moved, a foreign function) that is given the address of such bytes, a
  handle or a pointer to them. The function that writes is not the one
  that pinned, so the check asks for any pinned flag, not for an address.
- The pins are those of the thread (`iron_heap_track.c`, thread-local,
  no lock): the check reads every flag its thread pinned, and a flag
  pinned by a call of another task is a byte that task may be writing
  (with one table for all threads ThreadSanitizer reported a race between
  two tasks that each work on a place of their own,
  `borrow_accept/thread_optional_pins`). A task that leaves null a place
  a call of another task is using is therefore not stopped at its write:
  the task that pinned looks at its pins after an `await` and after a
  `parallel` loop, the first points at which it can see such a write
  without a race (`optional_pin/stopped_task_assigns`). The thread rule
  rejects the write without a lock where it runs (E0380).

Exact in both directions for a place reached through fields, optionals
and fixed arrays: the program stops if and only if the place is null
while the call runs (`optional_pin/stopped_*`, 18 programs: each read
the bytes of no value built by main; `optional_pin/kept_values`: the
place given another value, another place left null, a call under a call
on the same place, a local). Where the checker runs it may reject the
call first (five of the 18 with `--borrow-check=strict`: E0377 where the
receiver is an element of a list the callee changes, E0380 for the task,
E0374 for the unchecked pointer). The checker has
no rule of its own for this: a call whose callee may assign the place it
was given the value of is accepted, and stops when it does.

The stop is at the change, not at a later read: a method that reads
`self`, sets the place it was called through to null as its last action
and returns stops too, as the same method stops today when the place is
an element of a list it clears ("list changed while a pointer to one of
its elements is in use", #543) or an interface value it replaces (#650).
The owner of the place clears it after the call returns.

Not covered, each the same before the fix: a call of `init` by name on
the object the place is a field of (`gw.init(0)`: an `init` counts as
the making of a new object everywhere, #2494); a write through an
unchecked pointer whose type was cast away (`Ptr.cast[Void]` given to a
foreign `memset`, a cast to an object of numbers), or through an
unchecked pointer to the caller's local that the callee kept somewhere
other than its result.

Cost (`optional_pin/cost.iron`): none where the callee writes numbers
only or the place is a local (`quiet_*`); a pin and its unpin at a call
whose callee stores a value that owns memory or holds an optional
outside its own locals
(`pinned_*`: the flag's address pushed on the thread's list of pins
and popped, no lock); one load of the thread's pin count after each
store of such a value.

**An element of a bounded vector given by address (#2483).** A bounded
vector keeps its elements inline (`{ uint32_t len; T data[N]; }`), so a
method that changes its receiver, a `var` parameter and a pointer
parameter given `v[i]`, or a place inside it, work at an address in the
vector. Nothing moves there, which is why neither the pin of a list
(#543) nor the hold of an operand given by address (#2008, #2767) looked
at a bounded vector. But an element can cease to be one: `pop()` and
`remove(i)` hand it to a new owner, which releases it, `clear()` and a
vector assigned over it release it where it is, and the length then says
the slot holds nothing. A callee that reached the vector under another
name and did so went on with those bytes (measured on main at 23c35224
with valgrind: reads of freed memory for an element that owns a list or
a String, the bytes of no element for numbers; accepted by `check` in the
default mode, `E0377` where the checker runs). An interface value as the
element was stopped already, by the pin of the receiver (#650).

The state "is there" of an element is the length of its vector, as the
flag is for the value of an optional, so the element takes the pin of
#2336 with one more kind of entry:

- `iron_lir_pinned_place_below` (`lir.c`, the walk of #2336 with a second
  result) goes down from the operand through fields of objects and tuples
  held by value and elements of fixed arrays, and stops at the value of
  an optional or at an element of a bounded vector; it is called again
  for what that one lies in. `mark_optional_pins` sets `call.pin_opt_mask`
  for an operand given by address with either on its way, and for an
  argument that is a pointer made from a place (`*T`, `?*T`:
  `opt_pointer_arg_place`) with an element of a bounded vector on its
  way, under the conditions of #2336: not for a private local, not where
  the callee leaves no place null and shortens no vector. A callee without
  a body counts as one that may, except a method of a growable list whose
  elements and arguments are released and copied without running code of
  the program (`iron_lir_list_call_runs_no_code`:
  `book.levels[i].orders.push(o)` writes that list alone).
- `iron_type_stores_optional` says yes for a bounded vector: the table
  of `iron_lir_null_change_compute` then counts a store of a value that
  holds one outside the function's own locals, and `pop`, `remove` and
  `clear` are calls of functions without a body, a change in that table
  already.
- `emit_c.c` writes `iron_bvec_pin(&vector.len, iron_bounds_idx(i, len))`
  before the call and `iron_opt_unpin(&vector.len)` after it, for each
  bounded vector on the way, beside the pins of the optionals on the way
  (`iron_heap_track.c`: an entry is the address and `need`, 0 for a flag
  and index + 1 for a length, and is gone when the length is below
  `need`; a call lets go what it pinned in the reverse order, so the
  newest entry with the address is its own).
- `IRON_OPT_PIN_CHECK()` follows what can lower a length
  (`emit_may_null_optional`): `pop()`, `remove(i)` and `clear()` of a
  bounded vector, which `emit_bvec_method` writes out where they are
  called; `insert`, `reverse()` and `sort` of one whose elements hold an
  optional or a bounded vector (the flags and lengths in them move); and,
  through the type, every store and every call of a function without a
  body that #2336 lists. The check names the newest entry that is gone:
  of an element and the optional its vector lies in, both gone with one
  write, the optional.
- **A later operand.** The receiver and a `var` argument are addressed
  where the call is written out, after every operand has run, with the
  check of the index: an operand that shortened the vector stops there
  (`index out of bounds`). A pointer argument is made where the argument
  is written. The call emission checks its indexes again
  (`iron_bounds_idx`, inside `iron_bvec_pin` or alone when nothing is
  pinned), which gives the pointer argument the stop of the other two. A
  call with such an argument is not inlined (`inline_loses_bounded_pin`):
  with the body in the caller there is no call to check or pin at
  (`bounded_pin/stopped_index_number_inlined` read the bytes of no
  element).

What stops and what goes on is decided by the slot alone: the program
stops if and only if the vector has no element at the pinned index while
the call runs. `remove` and `insert` before the element, `reverse()`, a
vector at least as long assigned, the element assigned: the slot holds
an element, the callee reads the value now there, and nothing it reads
was released (the same answer as for a place that is not optional under
#2336). No program that ran without reading the bytes of no element is
stopped.

Tests: `tests/integration/bounded_pin_matrix.py`
(`test_bounded_pin_matrix`): where the vector is (a global, a field of a
global, a field of `self`, of an element of a list, of an element of
another bounded vector, of the value of an optional field), how the
element is given (receiver, `var`, a part as the receiver, `*T`, `?*T`,
a pointer or a receiver with a later argument that makes the change),
21 changes and two kinds of element: 1,516 programs, 550 that must stop
after "before" and 966 that must print what the script computes, under
valgrind. Main's compiler stops 66 of the 550 (the later argument of a
receiver, and the optional left null); every one of the 966 prints the
same with main's compiler. `bounded_pin_memcheck.sh`
(`test_bounded_pin_memcheck`): `bounded_pin/stopped_*` (13 programs: the
three of the issue, a String and a number as the element, a lambda over
a local vector, a function value, a `drop` block run by `clear()` of a
list in the element, an array of vectors, an inlined callee), in the
default build, the release build and with `--borrow-check=strict` (11
are `E0377` there); `kept_values` (36 calls that go on, a call under a
call, an early return, 80 calls deep, 200 calls and then the vector
emptied: every pin was let go); `cost.iron` (`quiet_*`: a callee that
writes numbers, a push to a list of plain values in the element, a
local, a pointer argument of a callee that reads; `pinned_*`).

Not covered, each the same before the fix: what #2336 lists (an `init`
called by name, a write through an unchecked pointer); the value of an
optional given to a pointer parameter (#2806: a pointer argument pins the
vectors on its way and not the optionals); a vector in an implementor
reached through an interface field that `is` narrowed, when the field is
given another implementor (#2849: the bytes the pin reads are then those
of the other implementor, and the same call on a plain field of the
implementor reads them as its own type); a pointer to an element kept in
a binding and read when no call is running (#2848); an element reached
through a view (#2821); a task that shortens a vector a call of another
task is using is seen by the task that pinned after an `await` or a
`parallel` loop, as for an optional (`borrow_accept/thread_bounded_pins`:
two tasks that each pin elements of a vector of their own, no report
under ThreadSanitizer).

A method of a bounded vector that is itself an element of another one
(`vv[1].push(mk())`) took the address of its receiver without the check
of the index (`emit_bvec_method` and the `push` it writes inline): an
argument that popped the outer vector left the method writing a slot
that held no vector, and what it pushed was never released. The address
is made with the check now (`place_addr_checked`), as the address of a
receiver of any other method is
(`bounded_pin/stopped_index_inner_vector_push`).

**An interface value in a null-checked field (#2336).** `self.t.peek()`
with `t: Tag?` and `peek` `readonly` gives the callee the bytes of the
value. The hold of the place (`HOLD_PLACE`, #2023) was taken for a
null-checked binding (`narrowed_optional_binding`) and not for a
null-checked field, which counted as a place without an address: a callee
that replaced the field read the list the replacement freed. A field of
something that has one address is now held the same way, by the address
of the optional (`operand_kept/kept_interface_optional_field`: 16 errors
under valgrind built by main). The walk that asks whether a place has one
address (`operand_place_has_address`) also goes through the value of a
narrowed optional on the way to a field (`self.a.t` with `a: A?`, `t` a
`Tag` or a `Tag?` narrowed in turn): the value is at the address of the
optional (`operand_kept/kept_interface_under_optional`: invalid reads
built by main), also when that optional is a handle (`a: shared Leaf?`;
the narrowed type is compared by value, the type of a narrowed optional
handle is not the same node as the optional's inner type).

When an operand is not kept (`operand_needs_hold`), each fact read from the
operation's own source:

1. *Nothing runs.* No later operand runs code (`operand_scan`: literals,
   bindings, field and element reads, casts, null tests, arithmetic and
   comparison of numbers, Booleans and strings, `len()` / `is_empty()` of a
   list or a string, a method of `String` that the runtime implements given
   plain values (`string_method_reads_values`: the stub `string_<method>`,
   so a method a `patch` adds is not one), `get` / `has` / `len` /
   `is_empty` of a `Map` or `Set` whose key is a number, a Bool or a
   `String` and whose result is a number or a Bool
   (`hash_method_reads_values`); everything else runs code), no operand is
   a function value, the callee is not one, and no later operand given by
   address may overlap the place (`places_may_overlap`; this applies to the
   copied and retained kinds only: a pin is never taken because of an
   operand given by address, since a pin would stop the callee's own
   legitimate change of the list).
2. *Nothing else reaches the place* (`place_is_private`). The root is a
   binding of the function that owns its value (a `val` / `var` that is not
   a match pattern's view, a parameter taken by value other than `self` and
   one lent by address), is not a `for` variable, is not boxed for a closure,
   has no address taken, is not a capture, is not a `heap` or arena handle,
   and the path from it has field and element steps only. Then only a later
   operand that names the binding can change it, and the operand is kept
   only for such a later operand. A read of the binding that ends in a
   number or a Bool (`p.count`, `xs[i].price`, `xs.len()`) hands the
   binding to nobody and is no mention (`operand_scan_plain_read`).
3. *The pin of a list is removed* by `prune_iter_pins` when no instruction
   between the pin and the unpin frees, releases, spawns, or calls a
   function whose summary says it may (the fact that removes a loop pin).
   For an operand's pin a `map` / `filter` / `reduce` / `forEach` / `sum`
   stage given a function whose summary neither frees nor spawns is quiet
   as well (`list_stage_is_quiet`), so that the stages still fuse.
   "Between" is the instructions on the ways from the pin to an unpin of
   the same list, and the walk leaves a block at its jump or branch. (It
   used to read on, in the successor it had queued last, from the index
   after the one it had reached, so an instruction after the unpin of that
   block, such as the `$drop` of the function value given to a stage, could
   keep the pin. Whether a quiet loop lost its pin then depended on the
   lengths of two blocks (#2881); #2388 changed those lengths and
   `quiet_stage_array_lock_reader` of `operand_kept_cost.iron` showed it.)
   A list that is a parameter, or a local that became a value, is one
   value wherever the function names it, so a loop over it inside a loop
   over it (or an operand held inside a held operand) pins and unpins the
   same value: the walk counts the pins of the same list that are open on
   the way and takes an unpin as the end only at count zero, and a block
   reached with two different counts keeps the pin (#2881: the walk ended
   at the inner unpin, the outer pin went, and the rest of the round read
   a buffer a callee had freed; `operand_kept/stopped_nested_*.iron`,
   `kept_nested_*` of `operand_kept_cost.iron`).

**What the callee changes by itself (#2007, #2050).** The keep above is
decided at the operation, from its operands. A callee that frees the place
it was lent (`f(g)` where `f` assigns the global `g`, or drops the element,
or runs a function value that does and that it found in a field of an
object, in a list, behind a handle, in a global or in `self`) shows
nothing at the call: no operand has a function type. What decides is
whether the callee is code of the program (`callee_runs`), for every kind
of operand, and each kind is then taken out again where the callee
changes nothing:

| Kind of operand | Kept by | Taken out when |
|---|---|---|
| a `String`, a function value, a handle, a value whose copy is a retain | the callee, on entry (`iron_lir_hold_lent_params`) | the callee's bit (below) is clear: nothing is added |
| a list, a map | the caller, a pin | `prune_iter_pins`: every instruction between pin and unpin is quiet by the bit |
| an interface value, an optional one, an enum whose copy is not a retain | the caller, a hold of the place (`HOLD_PLACE`) | `prune_match_holds`: a callee whose bit is clear, or whose summary frees nothing |
| any other value that may be copied implicitly and whose copy runs no `copy` block and its drop no `drop` block (an optional or an object holding a recursive enum, a fixed array of strings, an enum read from an element of a list) | the caller, the copy of a `val` binding; the `$copy` and the `$drop` carry the callee's name (`IronLIR_Instr.call.hold_for`) | `iron_lir_hold_lent_params`: the named callee's bit is clear; the slot then holds the bits of the place and owns nothing |
| a value that is not copied for a call (#2027: it owns a list, a map or a set, holds an interface value, or has a `copy` or `drop` block) | the caller, what the value owns (`$lent_pin` / `$lent_unpin`) | `prune_iter_pins`: every instruction between the two is quiet by the bit, as for the pin of a list |

A callee reached through an interface or through a function value has no
one name: its hold or copy stays. A part of a view (the payload an arm of
a match reads in place) reached through no handle or pointer is not kept
for the callee's sake: it lies in the place the view was read out of, and
the hold of that place covers it (`match_subject_needs_hold`). A parameter of an enum type whose place the
caller holds counts as the callee's own (`place_is_private`), as it did
when it was copied.

A hold of a place inside an element of a list pins that list
(`match_subject_lists`), as it does for an operand beside a function value
(#2023), by the pin under which the list may grow (#2310, "The pin of an
element lent by value", below). So a callee that grows the list it was
lent an interface value out of runs, and the hold goes with the value
(`operand_kept/kept_interface_in_element_list_changes`); one that clears
the list or removes the element stops. The checker rejects the call with
E0377 where it runs. An enum in an element is copied instead and its
callee may change the list in any way.

**A `for` variable is the element it copied (#2136).** The variable of
`for t in ts` is the bytes of the element, copied without a retain: what
it owns is released where the element is, so a keep taken on the variable
keeps nothing, and the pin of the loop only stops a change of the list. A
callee that replaces the element where it is (`ts[0] = ...`) freed what
it was lent, and so did a function an arm of `match t` calls: both keeps
took the variable to be covered by the pin, and a default build read
freed memory. Where an operand or the subject of a match is a `for`
variable, or a part of it reached through fields and elements only, the
keep is now decided for, and taken on, the element (`for_element_place`
in `hir_to_lir.c`): `ts[i]` with the list and the counter of the loop, as
if the program had written that. The kind of the keep, the place that is
held and the lists that are pinned are those of the element; the value
that is retained, pinned or copied is the one the operation is given.
The list of the element (`for_element_note`) is

- the list expression itself when it is private to the function
  (`place_is_private`);
- else, for a list that grows, the list value the loop took when it
  started: the buffer the loop reads and has pinned, whatever the
  expression names by now;
- else, for an array of fixed size or a bounded vector, which the loop
  reads from a copy of its own, the expression read again where that only
  reads (`match_place_reads_only`).

A hold of the element does not pin the loop's list a second time
(`hold_subject_lists`).

What changes against the compiler before, and nothing else does:

- the keep for the callee's sake (the table above) and the hold of a
  match subject are taken for a `for` variable, where they were left
  out. Not for the element of a list of the function's own: the callee
  and the arm cannot reach it;
- a keep that was already taken for a `for` variable (beside a function
  value, for a later operand that runs code, for an operand given by
  address) is the keep of the element: an enum out of a list is copied
  where its variable was held by an address nothing is released at, and
  an operand given by address is compared with the list the loop is over
  (`cancel(orders, o.account)` in `for o in orders` keeps `o.account`).
  A `for` variable still never counts as private for these, as before.

Left exactly as before: a loop over a temporary, which is the loop's
own; a loop over a view; an array of fixed size that cannot be read
again (reached through a call or a computed index); the variable inside
a lambda, where it is a capture. An interface value out of a list of
interface values has no one address and is held by its entry in the
order of the list (#2033, "An element of a list of interface values",
below).

What this does not reach, each still accepted by a default build and
still reading freed memory (the checker rejects all three with the E0377
of #1538):

- the variable read again after the call that replaced its element
  (`for s in xs { chg(); println(s) }`, `via(t) + via(t)`): the keep
  lasts for the call, and the variable goes on naming the old bytes. 12
  of the `for_element_by_*` fixtures were of this kind. Closed for a
  loop over a list or a view by the keep for the round, below;
- a later round of a loop over an array of fixed size or a bounded
  vector, which reads the element out of the copy the loop took when it
  started (#2136 as well);
- a later round of a loop over a list of interface values after a later
  element was given another implementor read its columns through the copy
  of the list the loop took, which had no column for an implementor the
  list did not hold. Closed by #2236: such a list has a column for every
  implementor from its first element on, so the copy has it too
  (`for_element_by_type_match` now runs clean without the hint;
  POINTER-SAFETY.md).

A value that is not copied for a call (an object that owns a list,
#2027) is kept by what the variable owns, which is what the element
owns. A hold of an element of a list follows `reverse()`, here and for
`match xs[i]` (#2020, below).

**A `for` variable is kept for the round (#2136 decision A, #2287).** A
keep at a call ends with the call, and the variable is read after it. And
where the round runs a function value read out of storage, a method
reached through an interface or a function without a body, the checker
follows nothing (#2135, #1740): with the list behind `self`, a `var`
parameter, a pointer or a handle such a program is accepted by `strict`,
replaces the element where it sits, and the pin of the loop does not
stop it, since the list does not change. So the generated code keeps the
element from the start of each round to its end (`keep_for_round` in
`hir_to_lir.c`), in every mode: the checker's verdict is not read, and
`--elide-checks` removes none of it (`elide_checks.c` knows the pin of
the loop and nothing of the keep).

The keep is the one an operand lent by value gets for a call
(`operand_hold_kind`, on the element `for_element_place` names), taken
for the round:

| The element | Kept by | A replacement in the round |
|---|---|---|
| a `String`, a function value, or an object, tuple, optional or enum made of these, of handles and of plain values | the copy a `val` binding makes, in a slot of the round (`$copy`, `$drop`): one count for each counted part | goes on; the variable reads the value it had |
| an enum whose copy makes another value (a recursive payload), in a list | the same copy; the variable reads it | goes on |
| an interface value or such an enum in an element that is held by its address | the hold of the place (`$match_hold`, the lists on the way pinned) | the release waits for the end of the round |
| a handle; a list, a map, a set; a value that owns one; a value whose copy or drop would run a block; a value with a part that is never copied (a `Box`, a `nocopy` object, a `StringBuilder`, an interface value with such an implementor) and no lock, channel or file in its own bytes (#2360) | what it owns, from its bytes (`$lent_pin_round`, the walk of #2027): counts retained, buffers pinned, that of a builder included (#2539) | goes on when it only releases counts; stops with the pin's panic when it frees or moves a buffer, or frees the cell of a box, the variable may read |

The value that owns a list or a table is not cloned for the round, though
decision A on #2136 names a copy "for the rest". A clone was built and
measured against main on the 2968 fixtures that have an expected output:
it changes what `borrow_accept/for_element_near_misses.iron` prints (the
body assigns `gs[0].tags[0]` and reads `g.tags[0]`, which every mode
accepts and which reads the new value through the buffer the variable
shares with the element), and what such a program prints would then
depend on whether the round happens to run other code that keeps it. The
pin changes the output of none of them: the variable reads what it read
before, and only a change that frees or moves a buffer it may read stops.

A map or a set is pinned for the round by its storage alone
(`EmitCtx.lent_storage`: the first array of the table, `keys` or `items`,
which `rehash` and `free` hand to `iron_mem_free` before anything else,
and `iron_mem_free` looks at the pins). The pin an operand gets
(`__hash.pin`, on `st`) stops every `put`, `remove` and `clear`, because
an operation may have been lent a value out of a slot. The variable of a
loop reads the table through its own copy of the header and is lent no
slot, so `books[i].levels.put(k, v)` run in the round goes on unless it
has to grow the table, as it did before the round kept anything. A list
keeps the pin it always had: `remove`, `pop`, `insert` and `clear` leave
a header that names slots whose values moved or were released.

*An interface value read out of a copy of its cell (#2359).* The bytes of
an element kept by what it owns may hold an interface value (a field, an
optional, an element of a fixed array or a bounded vector, a field of an
object in a field, the field of an implementor of another interface
value). An implementor that is large, in a program that constructs
another implementor, lies behind a pointer, and the bytes the variable
has then share that cell with the element: a method of the interface that
changes its receiver, called on the element by code the round runs, was
seen by the variable, while an implementor that lies in the bytes (a
small one, or the only one constructed) was read as it was when the
round started. What a program printed depended on which implementors it
constructs elsewhere. The keep of the round now yields the bytes the
variable reads, as the keep of an operand does (#2088):
`$lent_pin_round(slot, value)` with a result, which `keep_for_round`
stores into the variable. Where an interface value in the element can lie
behind a pointer (`emit_lent_value_takes`), the walk of the slot takes
each one (`<Iface>_lent_take`: a copy of the cell, an assignment of the
struct, with what the copy owns counted or pinned from the copy) and the
result is the read of the slot; `$lent_unpin_round` frees the copies
(`_lent_untake`). Elsewhere, and where the keep is removed,
`emit_settle_lent_holds` and `iron_lir_hold_yield_place` put `value` back
and the C of the loop is what it was. The copy a loop over an array of
fixed size or a bounded vector owns (`$loop_pin`) takes the cells of
every element in the same way when the loop starts, and `$loop_unpin_at`
and `$loop_unpin_rest` free them: every round reads its element out of
that slot already. The element of a list of interface values is not such
a copy (it is held by its entry and reads what a method left, #2327), and
an interface with an implementor the keep does not copy (`lent_type_unkept`:
a `drop` block, a lock, a channel, a file, a `nocopy` object) is not
taken: for it the difference between the layouts stays (#2891).
`tests/integration/for_round/cell_matrix.py` (426 programs: the ways the
value lies in the element by what is looped over, in the three layouts,
under valgrind) holds each combination to one model and the kinds of
#2891 to what they read today; the kinds `wide` and `iwide` of
`matrix.py` and `array_pins_matrix.py` model the change where it is as
not seen.

*Parts held by their place (#2326).* An element kept by what it owns may
hold, in its own bytes (a field, an element of a tuple, the value of an
optional, an element of a fixed array or a bounded vector kept in a
field), an interface value or an enum whose copy is not a count (a
recursive enum, one with a list payload, one whose payload has a `drop`
or `copy` block); the element can be such an enum itself, when it is not
copied for the round (its copy or its drop would run a block). A part of that
kind lent to a call or matched in the round is held by its place, which
parks what is released there and frees it when the call or the arm ends:
inside the round, under the round's pins on the buffers and cells of that
same value, so a round that ran before stopped at its own pin when the
keep was first tried (`operand_kept/kept_interface_in_element.iron`,
`kept_carried_for_variable.iron`), and such elements were left unkept and
read freed memory. The round now holds the place of every such part
itself (`$parts_hold(slot, list, index)` after `$lent_pin_round`, ended by
`$parts_unhold(slot)` after `$lent_unpin_round`). The parked value is
shared by every hold of the place and released by the last of them to
end (`iron_heap_track.c`), which is the round's: a call or an arm inside
the round frees nothing, and the value is dropped, with its `drop`
blocks, when the round ends and nothing of it is pinned any more.

`emit_parts_holds` (`emit_helpers.c`) walks the type of the element and
writes one `iron_match_hold` for each part, from the bytes in the round's
slot: the slot says which parts there are (an optional that has a value,
the length of a vector) at the start and at the end, and the address of
the part in the slot is the key of its hold. The walk goes through
objects, tuples, optionals and vectors and stops at what is not in the
element's own bytes (a list, a map, a set, a box) and at each part it
holds, whose drop is the one that parks. `round_parts_held_by_place`
(`hir_to_lir.c`) asks for the holds by the same walk and gives the
variable no keep at all where a part may lie where the walk does not go.
The address held is the one the loop read the element at: the loop's own
list value and counter, in the buffer the loop has pinned, which neither
moves nor is freed while the loop runs. A list of objects kept in columns
(`layout: soa`) has each member of the element in its column, and the
hold of a member is on `Iron_List_<T>_field_<member>(list, index)`, which
answers for either layout; `@_moved` carries the holds along when the
element is replaced, as for the hold of an operand (#2020).

A list of interface values that the element owns is behind a buffer of
its own: it is pinned as a whole by the registry of its columns, as a
list lent to an operation is, and the variable reads it where it is.

A call in the round that is lent an interface part of the variable by
value, with the hold that yields the value the callee is given (#2088),
takes the bytes of its key from the variable and not from the place
(`IronLIR_Instr.call.hold_key_round`, the number of the keep of the
round, set back to 0 by `iron_lir_prune_round_keeps` where it takes that
keep out). The place holds whatever the element holds by now, and the
callee was given the place's value whenever the interface had an
implementor kept behind a pointer and the variable's value otherwise; the
variable reads the value the element had when the round started, and so
does a callee given a part of it.

Cost of the holds, in instructions per round (callgrind, release build,
200,000 rounds whose body calls a function that may replace the element,
with the compiler before this change and after): an element that is an
object with one interface field, 37 before and 234 after; an element with
one field that is an enum whose copy is not a count, 19 before and 142
after. The rounds that paid nothing before read freed memory. A round in
which nothing changes shared state loses the keep and its holds
(`iron_lir_prune_round_keeps`) and pays nothing.

A loop over a view made in the loop header (`for h in self.items.view()`),
or over a slice of it made there with bounds that only read
(`for h in self.items.view().slice(a, b)`),
is the loop over the list (#2357), so its element is held the same way
(`borrow_for_element_gaps/view_holds_interface.iron`, which the checker
accepts and which runs clean; `for_view_of_list/slice_of_list.iron`).
**The round of a loop over a view (#2759).** A loop over any other view
(a binding, a parameter, the result of a call, a slice with a bound that
calls a function, a view of an array of fixed size or of a bounded
vector) pins nothing, and the bytes it covers may move or come to hold
another value (#2204). Until #2759 its round kept nothing of an element
that is or holds an interface value, an optional one or an enum whose
copy is not a count, and a default build of a program that replaces such
an element under the loop read freed memory (545 of 1,338 programs
sampled from the matrix below). The round now keeps such an element in
two ways at once (`over_view` in `keep_for_round`):

- what the element owns is kept as a value lent in place is
  (`HOLD_LENT`, `$lent_pin_round`): counts retained, buffers and cells
  pinned. This needs no address, so it is right whatever happens to the
  bytes of the view;
- each interface or enum part is held at its address in the view
  (`$parts_hold` with a view, `iron_match_hold_round_view`). A release
  at that address is parked until the end of the round only when it is
  the release of the value the round started with: the same size, and
  the generated `<T>_round_same_at` says that the bytes released name
  exactly what the round's copy names (the same tag, the same cells and
  buffers, compared by type, never as raw bytes: the tail of a union is
  not written) and that the value owns something. So a part that is
  replaced is released at the end of the round and the program goes on,
  as under a loop over the list. Any other release at the address (the
  bytes hold another value by then, or the value was changed in place
  before it was replaced) is not parked: it frees what the first way
  pinned, and the program stops at the pin. This hold never stops
  `take`, `pop` or `remove` (`iron_match_held_in` skips it): a view
  cannot say that its element is the one removed.

The guard of a `drop` block (`$round_guard`) is not told of these holds:
a part with a `drop` block that is replaced under a view stops as it did.
`iron_lir_settle_round_ends` does not take the keep's own glue for a
store into the program's slots (a `var` view was taken for "a slot made
before the loop that got such a value", which kept the keep to the end
of a round that had finished reading: a line of #2659).

What stops where it ran to its end before (the probing of #2759, all
with a later read of the variable that the run does not reach, or that
reads another part): a list inside the element that grows in place, a
part taken or popped and dropped by the callee, an element that also
owns a list replaced whole. The loop over the array or the list itself
stops for the same programs. One more stops only under the view: a part
changed in place and then replaced in the same round, which the typed
comparison does not know for the value the round started with.

Not covered: a round over bytes
whose element has left the container (a bounded vector popped under the
loop, a list that grew): the keep reads those bytes, for every kind of
element (#2772).

`tests/integration/for_view_route/matrix.py --default-build` is the
matrix (kinds of element by container, place, form of the view, route,
change and time), built without the marker and run under valgrind:
`test_for_view_default_matrix` runs one program in fifty-three.
`borrow_accept/for_view_holds.iron` is the conventional program.

What it costs (callgrind, `--release`, 200,000 rounds over a view of an
array of fixed size behind `self` whose body calls a function value of a
field and reads an interface field of the element, with the compiler
before this change and after): 47 instructions a round before and 202
after. The rounds that paid less read freed memory when the element was
replaced. A round in which nothing changes shared state loses the keep
as before.
Also not kept: a loop over a
temporary (the loop's own). A loop over an array of fixed size or a
bounded vector has no keep for the round: the loop owns its copy of the
array, next paragraph. An
interface value out of a list of interface values is not kept here: the
loop holds it by its entry in the order of the list (#2218,
`$round_hold`; `for_element_iface`).

**The copy a loop over an array owns (#2136, second half of decision
A).** A loop over an array of fixed size or a bounded vector reads every
element out of a copy of the array (`iterable_val` is a load of the whole
`Iron_BVec_<T>_<N>`), taken with no count. A round that replaces an
element where the array is kept leaves the copy naming what the element
owned, for the variable of that round and of every later one. No keep of
a round can reach that: a later round reads what an earlier one freed.

So the copy owns what it copied (`loop_copy_kind` in `hir_to_lir.c`),
from the pre-header to every way out of the loop:

- `LOOP_COPY_VALUE`: the bytes are stored in a slot of the loop and
  `$copy` makes them the copy a `val` binding would make (a count for a
  String, a handle and a function value; cells of its own for a
  recursive enum; a buffer of its own for the list in the payload of an
  enum, which is what the keep of a round does for that element too),
  ended by `$drop`. For the elements a round of a loop
  over a list keeps by a copy (`HOLD_COPY` with no `copy` or `drop`
  block), and for handles.
- `LOOP_COPY_COUNTS`: the same slot, with every counted part retained by
  `$lent_pin_round` and released by `$lent_unpin_round`. For an element
  that is not copied only because its copy or its drop would run a block
  of the program or release a handle, and that has nothing to pin and no
  part held by its place. No block runs for the loop; the `drop` block
  of an element a round replaces runs when it is replaced, as before,
  for an element the loop has finished with; one it has still to finish
  reading is guarded where the array lies and the replacement stops the
  program ("The elements of a loop over an array", #2398).

- `LOOP_COPY_PINS`: the same slot, with every counted part retained
  and every buffer and cell pinned by `$loop_pin` (the walk of
  `$lent_pin_round`, `emit_lent_value`, over the whole array). For an
  element that is or owns a list, a map, a set or a `Box`, or holds a
  part that is never copied (a `nocopy` object, a lock, a channel): what
  a `val` binding would clone or may not copy. It is the keep the round
  of a loop over a list has on its one element, taken for every element
  the loop has still to read:
  - the end of a round, on every way out of it (a `DROP_ENTRY_ROUND_END`
    entry first on the round's scope), lets go what the element of that
    round owns: `$loop_unpin_at(slot, index)`, then `__for_done = index
    + 1`, a load, an add and a store in the code of the function;
  - every way out of the loop lets go what the elements from
    `__for_done` on own: `$loop_unpin_rest(slot, done)`. After the last
    round that is nothing; after a `break` or a `return` it is what no
    round was started for.
  A change that only releases counted parts goes on and the variable
  reads what the element had. A change that frees or moves a pinned
  buffer or cell (the element of the round or a later one replaced, its
  list grown past its capacity or cleared, the vector emptied, the whole
  array replaced) stops the program with the pin's panic before anything
  reads freed memory: the run-time end of what E0377 rejects where the
  checker follows the change, and what a list stage over such an array
  does (#2266). A change of an element the loop has finished with is not
  stopped. The count is not written by the glue: a slot only glue writes
  was narrowed to a byte by the value ranges of the emitter, since the
  only store the function had in it was a zero.
  The three glue names are known to `shared_change.c` and
  `func_summary.c` as the names of `$lent_pin_round` are (they change
  no place and free nothing that was not released elsewhere), and not
  to `prune_iter_pins`, which pairs a pin with an unpin of the same
  slot and would take the start out alone: the whole keep goes by its
  number, in `iron_lir_prune_round_keeps`, or stays.

Each round reads its element out of the slot (`_slot.data[i]`; the
generated C copies no array per round). The variable is then a part of
storage only the loop can name: `for_element_note` and
`for_var_elements` are not told about it, so a call that is lent the
variable and an arm that matches it take no hold on the element in the
array.

The copy is a keep in the sense of `iron_lir_prune_round_keeps`: its
start (the store and the glue call, one run of the pre-header) carries
the number of the keep, its ends are `DROP_ENTRY_ROUND_END` entries on a
scope around the loop, and the read of each round carries the number
with `IronLIR_Instr.round_aux`, which the pass does not take for a part
of the start and removes with the keep. Where nothing between the
pre-header and the ways out may change a place that is not a local of
the function, all of it goes and the loop compiles to the C it compiled
to before, value numbers aside (a loop with a `return` in it keeps an empty
block and a label where the end of the copy was). A loop over a part of a `val` of the
function, over a temporary, and the loop a list stage is lowered to
(#2266) get no copy. Nor does a loop over a part of the variable of an
enclosing loop that nothing keeps (`for_vars_unkept`: no keep of the
round and no copy of its own, as for an outer element with a part the
walk of the holds does not reach): those bytes may name what a round
released, and a copy made of them would count what is freed and release
it again when the inner loop is left, an invalid free where there was an
invalid read.

- `LOOP_COPY_HOLDS`: `LOOP_COPY_PINS`, and the loop holds the place of
  every part of every element that an operand is held by its place for
  (`round_parts_held_by_place`: an interface value, or an enum whose copy
  makes another value, in the element's own bytes). For an element that
  is such a part or holds one and is not copied (an interface value, an
  optional one, an object, tuple or vector that holds one, an enum with
  a lock, a list or a `nocopy` payload). These were the kinds left
  reading freed memory after #2635.
  A call that was lent such a part of the variable and an arm that
  matched it used to hold the part by its place in the array (#2191,
  #2202), and what was released there was parked and freed when the call
  or the arm ended. Pinned by the loop alone, the parked value could not
  be freed then, and programs that ran clean stopped (40 of 150 of the
  fuzz area `typefor`, 12 of 150 of `forkept`, measured for #2635). So
  the loop holds those places itself, as the round of a loop over a list
  does with `$parts_hold` (#2326):
  - `$loop_pin(slot, array)`: after the pins, `iron_match_hold` on the
    address of each part in the array, keyed by the address of the same
    part in the slot (`emit_parts_holds` for every element). The second
    operand is the read of the array and names its place; where that is
    not storage the emitter writes no hold, since a hold on a copy keeps
    nothing, and the loop has its pins;
  - `$loop_unpin_at` and `$loop_unpin_rest` (`call.loop_holds`): after
    the pins of an element are let go, its holds end and what was parked
    for them is released. Nothing of it is pinned by then.
  A value that is replaced where the array keeps it (the part, the
  element around it, the whole array, the object the array is a field
  of) is parked and the variable goes on reading it, in the round of its
  element and in a later one. A second value put there is released as
  any other. The variable is storage only the loop names, so a call or
  an arm in the round takes no hold of its own.
  A hold goes by an address. `loop_hold_lists` decides whether the array
  is a place the holds can go by (a binding, a field or an element all
  the way down, with no index that would have to run twice), and which
  lists it lies in: those are pinned for the loop by the pin under which
  a list may grow and its other elements may be inserted and removed,
  the holds following the array (#2310, `iron_list_grow_pin`), and are
  let go last. A bounded vector that holds the array shifts and reverses
  with its holds (#2045, #2020). What moves an element out without a
  release at its place stops the program, as it does under the hold of
  an arm: `pop()` and `remove(i)` of an element the loop has still to
  read, of the vector itself or of a list the array lies in (`remove()
  of an element that is in use`), `take()` of a held part, clearing or
  freeing a list the array lies in (the pin's panic). An element the
  loop has finished with may go.
  Where the array is no such place (the result of a call that is not a
  temporary of the loop, an index that is computed below a list), where
  it lies in a list laid out by column (`layout: soa`: its columns do not
  carry the grow pin, and a hold in one would stop the next `push`), and
  where it is a parameter taken by value (the function's own bytes: the
  caller keeps the array for the call, and what is released is released
  at the caller's place; `value_reads_storage`), the
  loop has the pins alone: a replacement that only releases counted
  parts goes on, one that frees a buffer or a cell stops with the pin's
  panic. Nothing reads freed memory either way.
  A part the walk does not reach (`ROUND_PARTS_UNREACHED`) leaves the
  loop as it was, with no copy.

A local array assigned by the body of its own loop, which is E0377 on
every build and is built only by `--no-borrow-check`, keeps reading
freed memory (`for_element_fixed_array_replaced`): the store of a local
is no reason for a copy.

Two programs that stopped now run, as #2274 said they would once the
copy owned what it copied: an arm of a `match` on the variable holds
nothing in the vector, so `remove`, `pop` and `clear()` of the element
the arm reads hand out or release the vector's element and the arm goes
on with the loop's. `operand_kept/handed_out_for_remove` is
`kept_for_remove` with its output, and the `for` reader of
`bounded_moved_sweep.py` expects no stop.

Tests: `tests/integration/for_round/array_matrix.py`
(`test_for_array_matrix` runs one program in fifteen),
`tests/integration/for_round/array_pins_matrix.py` for the pinned kinds
(`test_for_array_pins_matrix`, one program in eleven: the model says for
each program whether it reads the copy or stops, and that a change of a
finished element never stops; the kinds `holder` to `ioptshape` are the
ones whose places the loop holds), `borrow_accept/for_array_pins.iron`,
`borrow_accept/for_array_copy.iron`, `borrow_accept/for_array_holds.iron`,
the `for_iface` reader of `bounded_moved_sweep.py`, and the
`for_element_*` fixtures
over an array or a bounded vector in `borrow_for_element_memcheck.sh`.

*Parts that are never copied (#2360).* An operand with a part that is
never copied (`iron_type_nocopy_part`, `iron_type_lent_part`: a `Box`, a
`nocopy` object, an interface value one of whose declared implementors
is or holds either, an enum with such a payload) is lent where it lies
and has no keep, so `hold_kind` answers `HOLD_NONE` for it. The variable
of a loop is the bytes of such an element all the same (a method called
on `x.b` reads the box through them), and it was given no keep at all:
the three programs of #2360 read freed memory. `keep_for_round` now
keeps such an element by what it owns (`round_keeps_nocopy`, then the
row of the table above for a value that owns a list): the walk copies
nothing, retains every counted part, pins every buffer and the cell of
every box (`Iron_Box_<T>_free` looks at the pins), goes through a
`nocopy` object as through any other and through every implementor of an
interface value, and the places of its interface values and enums are
held as for #2326. So an element that owns a box stops at the pin when
the round replaces it or frees the box
(`borrow_for_element_stops/element_owns_box.iron`, `element_is_box.iron`,
`element_box_freed.iron`, `element_holds_box_owns_list.iron`), and one
whose never-copied parts own no buffer and no cell goes on, the variable
reading what the element had (`borrow_accept/for_round_nocopy_parts.iron`).
What lies behind the cell of a box is not walked: it is read through the
cell, where it is.

*A lock, a channel or a file in the element (#2381).* The operand keep
gives a value that holds one no keep (`hold_kind`: it is lent where it
lies), and until #2381 the round gave it none either, so one such part
took the keep of every other part away. The walk that keeps a value by
what it owns (`emit_lent_stmt`) now takes a count of a `Mutex`, an
`RWLock` and a `Channel` (`Iron_mutex_retain`, `Iron_channel_retain`,
`Iron_RWLock_<T>_retain`, the counts a guard and a spawned task take)
and gives it back from the same bytes when the keep ends
(`Iron_<Kind>_<T>_destroy` on a copy of the pointer: the bytes may be
those of a place and are not cleared). The last count frees the lock and
drops what it guards, as the drop of its owner would have: for a lock
whose element the round replaced that is the end of the round, so a
`drop` block of the guarded value runs there and no longer at the
replacement (the same as for the object behind a `shared` handle). A
`FileHandle` is a descriptor and a stamp and owns no memory: it is
passed over, and the variable's bytes of a file that was closed by
replacing its element name a closed file (`iron_filehandle_close` and
every operation go by the stamp). `round_keeps_nocopy` no longer asks
whether the element holds one. A guard cannot be in an element (E0386).
The same walk is the keep of an interface value held by its place, so
an implementor that holds a lock has it counted for that hold too.
`tests/integration/for_round/matrix.py` has the kinds `locked`,
`rwlocked`, `chan`, `optlock`, `lockslot`, `vault`, `gated` and `filed`
for it: 1728 programs over the six places of the list, all of which read
what the model says; with the compiler from before the change 604 of
them made a memory error or read another value.
`borrow_accept/for_round_locks.iron` has the programs of the issue.

A part of the variable that is never copied, given to a function, is
lent as a part of the variable (#2388, decision A there): `f(x.slot)`
reads the lock, the box or the `nocopy` object the element had when the
round started, as `x.slot.lock()` and `x.note` beside it do, whatever
the element holds by now. The lowering always named the variable
(`lower_expr` of the argument, with `args_by_addr` set for a parameter
that is lent its argument), but the SSA step let the slot of a variable
whose part is lent, and not written, become a value
(`ssa_collect_addr_taken`: "a place made of fields only that is lent
stays promotable"), and the value stored in the variable of a loop is
the read of the element (`GET_INDEX`), whose address the emitter
resolves to the element where it lies (`emit_place_addr`). So the
callee read the element as it was by then, with the list pinned for the
call, in a round that did nothing else with the variable, and the
variable's bytes in a round that called a method on a part of it (which
keeps the slot), and with the optimization passes left out
(`IRON_LIR_SKIP=copyprop,sle`). The slot of a loop variable is now
marked (`alloca.for_variable`) and stays in memory where a part of it,
or the whole of it, is given by address: the address is the slot's in
every round. What the bytes own is kept by the round (#2360, #2381), or
by the copy the loop over an array owns (#2136), so the part is good
for the whole call; the list is no longer pinned for such a call, since
nothing of its buffer is lent. The keep and the guard of the operand
are still decided for and taken on the element (`operand_keep_place`,
`$lent_guard`, #2390): a callee that itself releases the part of the
element is stopped as before. The mark is set where something keeps
what the variable's bytes own (the round, the hold of an interface
value, the copy of a loop over an array, a `val` or a temporary that
nothing can change), and for an element that owns nothing (a `nocopy`
object of numbers), which needs no keep. A variable that nothing keeps
is lent as the element where it lies, as it was: the variable of the
loop a list stage (`forEach`, `map`, `filter`, `reduce`) is lowered to
is read once, as the operand of the stage's function, and is the
element as it is by then (lent as the variable, a function that
replaced a part of the element in place went on to read the part it
had released: `stage_keep/matrix.py` has those programs).

A lambda that is run by the callee it is given to, and a task that is
awaited in the block that starts it, borrow a variable with such a part:
the env is given its address (`Iron_CaptureEntry.is_borrowed`,
`emit_receiver_addr` at `MAKE_CLOSURE` and `SPAWN`). That address went
the same way: the load of the variable that is the capture was forwarded
to the read of the element, so `run(func() -> Int { return f(x.slot) })`
read the element as it is by then, and the variable once a lent call
stood beside it. The slot of a loop variable stays in memory for a
borrowed capture as well (`ssa_mark_borrowed_for_variable`, and
`lir_collect_receiver_loads` keeps the load of the capture from being
forwarded by copy propagation and store-load elimination). A task then
reads the variable's bytes until it is awaited, which no operand of a
later instruction of the function shows, so the keep of a round in
which a `SPAWN` reads the element is not ended early
(`iron_lir_settle_round_ends`): it ended after the last read the
function itself made and the task read a lock the round had let go,
which a round with a method called on the variable before the task
already did before this change.
`tests/integration/for_round/lent_matrix.py` (`test_for_lent_matrix`
runs one program in nine) has the part by its kind and by the way it is
reached, what it is lent to or who lends it (a lambda, a task), what
else the round does with the variable, where the list is and what is
replaced, each built with and without the passes; `borrow_accept/for_round_lent_parts.iron` has the
programs of the issue. The
`drop` block of a `nocopy` object runs when the round replaces the
element, as it did, and the variable goes on reading the bytes, whose
counted parts the round retained; that the block has run by then is
#2382 (the round's side of #2320, whose decision is to stop the
program).

*A builder in the element (#2539).* A `StringBuilder` is a `nocopy`
object of three numbers, the first of which is the address of its buffer
(`string.iron`). The walk went through it as through any object and found
nothing to keep, so the variable of a round went on with the address of a
buffer that the builder had since moved (`iron_sb_grow_to` is a
`realloc`), given to a String (`finish()`) or freed (its `drop` block).
Where the checker follows the change this is E0377 (#2344); where it does
not, the program was accepted and read freed memory: a default build
(`for x in xs { xs[0].run() }` with `run` adding to its builder), a
function value read out of a field behind `self` (#1740), the inner loop
of a nest, an interface value whose method reaches itself through a
global, a view of an array of fixed size behind `self`. 396 of the 1,512
default builds of the builder cells of `for_view_route/matrix.py` did.

`emit_lent_stmt` now pins the buffer of a builder
(`iron_list_iter_pin` on `.data`; a builder without a buffer has nothing
to read), and the three places of the runtime that move a buffer or give
it away ask the pins first (`IRON_SB_PIN_CHECK` in `iron_string.c`:
`iron_sb_grow_to`, `iron_sb_finish_with_slack`,
`Iron_stringbuilder__release`) and stop the program with
`iron_sb_pinned_panic`: "StringBuilder changed while a for loop is
reading the element it is in". The check is one relaxed load of the pin
count on paths that call the allocator anyway; `push_str` and its kin,
which are inline and grow through `iron_sb_grow`, are untouched. Since
the walk is the one every keep by what a value owns uses, the builder is
pinned wherever it lies in the element (a field, an optional, a tuple, an
array of fixed size or a bounded vector, an enum payload, an implementor
of an interface value), under a view as under the list (`over_view`), and
for the copy a loop over an array of fixed size or a bounded vector owns
(`$loop_pin`: every element the loop has still to read, as for a list in
the element). An operand with a builder in its own bytes has no keep
(`hold_kind`: it is lent where it lies). A value that holds an interface
value one of whose implementors holds a builder is kept for a call by
this walk since #2431, so the builder is pinned for that call as well;
a method that changes such an implementor under the call was stopped
before it changes anything by the guard of #2391 ("an object that is in
use was changed"), with the builder as without, so no program that ran
stops for the pin (ten programs, the same outcome with the compiler
before and after). A builder added to through its interface value by
index, by a `var` parameter or by a method of its holder runs as it did
(`for_round_builder.iron`).

What goes on: `clear()`, `commit(n)` and whatever is added within the
capacity, which move nothing; the builder of another element; the
element's own after the round's last read of the variable
(`iron_lir_settle_round_ends`), and in a round that changes nothing
shared (`iron_lir_prune_round_keeps`). A builder that is replaced or
dropped under the round was stopped before, by the guard of the round (a
builder has a `drop` block, #2382), and still is, with that panic.

What stops and did not read freed memory (a probing pass of about 1,250
programs over the position of the builder, the container, the route, the
change and the read, each built with the compiler before and after: no
program reads freed memory any more, 317 did, and no pin outlives its
loop on any way out). Both families stop the same way on main when the
element holds a list in the place of the builder, which is the rule a
builder now follows:

- under a loop over a list or a view, a round that uses its variable
  after the change without reading the buffer it had: it reads another
  part (`r.n`), or gives the variable or the builder to a function
  (`hook(); show(r)`, `add(r.sb, grow_one())`), which is lent the element
  where it lies and read the builder as it is now;
- under a loop over an array of fixed size or a bounded vector, whose
  copy is pinned whole when the loop starts and let go element by
  element at the end of each round (`$loop_pin`): the builder of the
  round's element changed after the last read, the builder of an element
  still to be read changed at all, also in a loop that never reads its
  variable. An element the loop has finished with changes freely. The
  same pins make a pass over N elements cost N squared steps in the pin
  table when the body changes shared state (200 passes over a bounded
  vector of 1,000 rows whose body calls a function that adds to a global
  builder: 11.7 million instructions before, 876 million after; with a
  list in the place of the builder 877 million before and after, #2854).

What it costs (callgrind, `--release`, the compiler before this change
and after): 200,000 rounds over a list behind `self` whose body calls a
function value of a field and reads `r.sb.len()`, 134 instructions a
round before and 222 after (the pin and its release); the same loop over
a global with nothing shared changed in the body, 5,307,205 instructions
before and 5,307,133 after (the keep is pruned); 2.2 million `push_str`
on one builder with a `finish()`, 58,498,120 before and 58,498,275 after.

The checker is unchanged: the programs it accepted are accepted, and the
ones this issue named now stop where they read freed memory. They are
still to be rejected where the rule for the loop variable can name the
element (the inner loop of a nest in `note_loop`; a function value behind
`self` is #1740): `borrow_for_element_gaps/inner_loop_holds_builder`,
`function_value_holds_builder` and
`view_fixed_function_value_holds_builder` stay there, listed as
`builder_gaps` (stopped at the pin of the builder), and #2856 holds the
three routes: none is special to a builder, the same programs with a
list in the element are accepted and stop at its pin.

Tests: `tests/integration/for_round/matrix.py` has the kinds `builder`
(grown, finished, given room, replaced), `optbuilder`, `builders` (two in
an array of fixed size) and `sink` (an implementor added to through the
interface) over the six places, three routes, both targets and four
exits: 960 programs, of which 480 read what the model says, 352 stop at
the pin of the builder and 128 at the guard of the round; with the
compiler from before the change 300 of them made a memory error or read
another value; `for_view_route/matrix.py` holds every `objbuilder` cell whose
builder is added to before the round reads to a stop with this panic
(`builder_stops`), in the checked and the default build, and has no known
gap left; `borrow_for_element_stops/builder_through_interface_self`,
`builder_method_on_subscript` (default build only) and
`builder_finished`; `borrow_accept/for_round_builder.iron` for what goes
on; and the twenty fixtures of #2344 and #2414 whose element holds a
builder (`for_element_*builder*`, `for_element_by_interface_view_slice_inner`),
which `borrow_for_element_memcheck.sh` listed as reading freed memory
when built without the rule and now holds to the stop.

`tests/integration/for_round/matrix.py` has the kinds `boxed`, `token`,
`named`, `res`, `ifbox`, `boxshape` and `slot` for it: 1928 programs, of
which 1872 read what the model says and 56 stop at the pin; with the
compiler from before the change 804 of them made a memory error or read
another value.

*Which rounds pay.* Every loop over a list or a view whose element owns
memory gets the keep where it is lowered, and each instruction of a keep
carries its number (`IronLIR_Instr.round_keep`, positive on the start,
negative on the ends, which sit first on the scope of the round and so
run last on every way out). `iron_lir_prune_round_keeps`
(`lir_optimize.c`), run once after `iron_lir_hold_lent_params` and before
SSA construction, takes the whole keep out again, slot included, where no
instruction between its start and its ends may change a place that is
not a local of the function: `iron_lir_instr_changes_shared` with the
function's own locals left out, which is the question a function asks
about what it was lent (`shared_change.h`), asked of the round. One call
is added to what that table takes for harmless: `out.push(v)` on a list
that is a local slot of the function (`round_quiet_call`). The runtime
appends and releases nothing, and the buffer it may move lies in no
element; the table counts it because a pin on a lent list asks about
moved buffers too. A loop whose keep is taken out compiles to the C it
compiled to before. A keep stays where the round runs a function value,
a method through an interface, a function of a library or a foreign
one, a function of the program that itself changes a place that is not
its own, a runtime function given anything but plain values, or assigns
through a handle, a pointer, a global or a `var` parameter. In a
function lifted from a lambda, which is in SSA form before the pass
runs, the keep that makes the variable read a copy stays (the copy is an
operand of a phi by then).

Measured (callgrind, release build, 200000 rounds each, the round calls a
function value read out of a field of `self`), instructions added to a
round: 39 for a `String`; 80 for an object of two Strings and an optional
one; 135 for an object that owns a list (a count and a pin); 137 for one
that owns a map; 534 for a recursive enum of two leaves, whose cells are
copied (#2196). 42 for `self.last = s` and 39 for `m.put(s, n)` on a
local map, which keep the round though they replace no element. 0 for
`t = t + s.len()` and for `out.push(o.fills.len())` on a local list: the
keep is taken out and the generated C is the C of main.

*Where the keep ends.* The keep is for what reads the element as the
round found it, and a pin held longer than that stops programs that ran:
`for r in self.rows { println(r.cells[1]); self.hook() }` reads the
variable and then replaces the element, every mode accepts it (the
variable is not read after the change), and with a pin held to the end
of the round the replacement stopped. The generated test of #2135 found
it (`prog_fuzz_borrow_elemroute`, the near miss `before`: 17 of 300
programs); no fixture had the shape. So the lowering offers an end of
the keep wherever a statement of the round ends or a block of it begins,
after the condition of an `if`, and on the way past the body of an `if`
without `else` (`round_offer_end`; nothing is offered inside a loop of
the body), and `iron_lir_settle_round_ends` (`lir_optimize.c`, run right
after lowering) leaves, on every way through the round, the first one
after which nothing that reads the element as it was can be reached
before the round is over, and takes the others out.

What reads it: the slot of the variable, the slot of the index (an
element read where it sits), the values the start of the keep made, and
by a fixed point over the function every value computed from one of
these that can hold a pointer, and every slot of the function such a
value may be written to: the slot a store names, and for a call the
slots given beside the value whose type can hold a view or a pointer (a
callee copies what it stores). It errs to the side of keeping: a
narrowed optional, the variable of an inner loop and every temporary
read the element. One thing is taken to own its value: a local declared
with `val` or `var`, or bound by a pattern whose payload is copied for
it, whose type holds no view and no pointer (`iron_type_may_borrow`),
marked where it is declared (`round_mark_owned`: its slot, or the value
it was bound to when that value was made by the declaration). A binding
and an assignment copy (a count for a `String`, a handle or a function
value; a list is never duplicated implicitly, E0328), and a view is
stored in no field, tuple, optional, list, enum payload or closure
(E0369; the enum payload since #2615), so a view
or a pointer in a local is the one way a local can still name memory of
the element. A view bound in the round keeps it while the view can be
read (`borrow_for_element_stops/view_read_after_change.iron` stops at
the pin; main read freed memory). No end is used, and the keep lasts for
the round, when a view is assigned to a variable made before the loop,
which is read after the round (`view_kept_past_round.iron`); when a
pointer into the element is written anywhere but straight into a local
(a field behind a handle, a callee that may keep it), because code that
names no local can read it back (`pointer_behind_handle.iron`); and in a
function already in SSA form, where the two slots are gone. A global,
the caller's variable and what lies behind a handle are otherwise not
locals of the round: what is written there is read by other code, which
the keep never covered.

Which ends stay: the ways through the round are walked from the start of
the keep with the state kept or ended. A good end reached while kept
ends the keep; an end reached after that goes, the ends on the ways out
of the round included. Where a way that ended the keep meets one that did
not before another end, the ends used on the first are dropped and the
walk is done again; in the worst case the keep ends where the round
does. The way past an `if` without `else` gets a block of its own for
its end, made when the function is done so that no other block is
numbered differently, and taken out again when its end goes: a loop
whose keep is taken out still compiles to the C of main.

`borrow_accept/for_round_ends_early.iron` has the loops that must run as
they did: the read and the change in a body, in the condition and the
arms of an `if`, in an arm of a `match` with a payload, with copies of
parts bound to locals, a `var` a closure shares, an interface value, the
variable of an outer loop, and `continue`, `break` and `return` after
the end; it changes the lists after each loop, which a pin left behind
would stop. Two independent reviews wrote probe programs against it,
2738 in all, of which 2480 build; each was built with main's compiler
and this one and run under valgrind. They found what the first two forms
of this got wrong (a view in a variable made before the loop and a
pointer behind a handle, which ended the keep too early; a read and a
change inside one statement, copies bound to locals, the binding of a
match arm, a captured `var`, an interface value and an outer loop
variable, which kept it too long), and on the final form no program has
a memory error that main does not have. What still stops where main
ran, three of the 2480: a read and a change inside a loop of the body
(`while k < 1 { println(r.cells[1]); self.hook(); k += 1 }`), and a
`var` view made before the loop that is given to a call beside a part of
the element. A read that is after the change only on a way the run does
not take (`if c { read } else { change } ... if rare { read }`) stops as
well. These are the price of a pin (#2351). The pass that takes whole
keeps out runs after this one, so a round that changes nothing before
the variable is last read keeps nothing.

*A `val` list of the function.* A loop over a part of a `val` of the
function that owns its value, that no closure shares and that is reached
through no handle (`place_is_private`, and the binding is no `var` and no
parameter) gets no keep: the type checker lets nothing change such a list
in any build (E0235, E0267), so no element of it can be replaced.
`operand_kept_cost.iron` (`quiet_for_private_list`) is that loop, and
pays nothing. A `var` list of the function is kept like any other: the
round can hand it to a `var` parameter, or a writable view of it taken
before the loop to a callee, and either replaces an element in a build
that accepts it (`for_round/matrix.py`, places `local` and `localview`).
A list taken by value is the caller's buffer and is kept (`byvalue`).

A change of a local of the function written in the body of the loop
itself does not keep the round (`for_element_handle`: a private list of
handles assigned in the body): that is the error of every build, which
only `--no-borrow-check` builds.

The checker's rule is unchanged: E0377 does not wait for the variable to
be read again, and the fixtures of `compile_fail/borrow/for_element_*`
are rejected as before. What changed is what they do when built without
the rule (`borrow_for_element_memcheck.sh`): of 89, 58 run clean under
valgrind with leak checking, 10 stop at the pin (the element owns a list,
a map or a set, or the list is added to under a loop over a view of it
made in the loop header, #2357), and 21 still read freed memory (the
kinds not kept: a loop over an array of fixed size or a bounded vector).
Of the gaps in `borrow_for_element_gaps/`, `view_var`
ran clean though the checker accepted it (it is rejected since #2427:
`compile_fail/borrow/view_no_one_name_loop_var_two_lists`), and
`function_value_field_list`, the program of #2287, moved to
`borrow_accept/`; the two fixtures of #2326
(`function_value_holds_interface`, `function_value_enum_block_payload`)
and `view_holds_interface` run clean as well, because the round holds
the places of those parts; `view_bound_list_grows` and
`view_slice_holds_interface` are rejected since #2376 (they moved to
`compile_fail/borrow/view_read_by_function_value_loop_*.iron`).
`borrow_accept/for_round_held_parts.iron` is the element of #2326 (an
interface value, an optional one, two in a vector and a recursive enum in
one object; an enum with a `drop` block in its payload; an enum with a
list payload) replaced as a whole, part by part, where it is, in a call
that was lent the part and in an arm that matched it.
`borrow_accept/for_round_keep.iron` is the
program of #2287 with the list behind `self`, a handle in a field and a
`var` parameter, for Strings, objects of Strings, handles, optionals and
a recursive enum, with `break`, `continue` and `return` out of the
round, a loop inside a loop, a map and an object that owns a map updated
where they are, and an element with a `drop` block;
`borrow_for_element_stops/` holds the cases that stop at the pin (the
element is a list, the element owns one). `for_round/matrix.py` writes
every kind of element by where the list is (a field of `self`, behind a
handle in a field, a `var` parameter, a parameter taken by value, a local
handed to a `var` parameter, a local whose writable view is given to a
callee), the route, the change and the way out of the round: 1952
programs, 1676 read what the model says and 276 stop at the pin, none with a memory error or a leak; with the compiler from before the keep 1456 read what the model says and 496 have a memory error or read another value.
`test_for_round_matrix` runs one in nine.

Cost, in instructions (callgrind, release build, before and after).
2000 rounds over 8 elements, with a callee or an arm that assigns a
global `String`: a recursive enum out of a list 5,149,286 and
20,945,941, where `note(ts[j])` in a `while` loop is 19,187,716; out of
an array of fixed size 5,016,471 and 19,437,158 (`note(fs[j])`:
20,291,132); a part of an object (`note(w.t)`) 5,149,278 and 20,945,933
(`note(ws[j].t)`: 19,187,708); a `match t` whose arm calls such a
function 2,233,250 and 3,537,490. A callee that changes nothing:
4,672,037 and 4,744,063 (the slot of the copy that was taken out again).
A loop over a list of the function's own: 122,895,896 and 122,895,919.
The copy of an enum out of a list is the whole value, so a recursive
walk that hands each child to itself and changes a place that is not its
own (`for c in children { listing(c, depth + 1, out) }` with `out` a
`var` list it pushes to) copies each subtree once for every level above
it: 20 walks of a tree of 2047 nodes, 65,325,215 and 169,577,197. A hold
of the element would cost no copy (#2196; it follows `reverse()` since
#2020).

The parts:

- `shared_change.c` computes one bit per function on the LIR before SSA
  construction: *may change a place that is not its own*. An instruction
  sets it when it stores a value that may own memory anywhere but in a
  local slot of the function (a global, a field or element behind a
  parameter, a pointer), releases a handle whose pointee runs code, frees,
  spawns, awaits, runs `$drop` / `$copy` glue that runs code on anything
  but a local, calls a function value, or calls a function whose bit is
  set (fixpoint over the module). A function without a body sets it unless
  it is on a short list of runtime functions that read values and cannot
  run program code (`runtime_reads_values`: `len` / `is_empty` of a list,
  `len` / `get` / `has` of a map with a plain key, `println`, the
  `string_*`, `jsonnative_*` and `time_*` stubs given plain values or
  local slots, bit and SIMD arithmetic). Runtime functions that keep
  closures (ml hooks, audio callbacks) are not on it, and
  `borrow_operands_memcheck.sh` fails if a file whose stubs are on the
  list starts to store a closure.
- `iron_lir_hold_lent_params` (Pass 1.6 of `hir_to_lir.c`): in a function
  whose bit is set, each parameter taken by value whose copy is a retain
  and nothing else (`String`, function value, handle, and an object,
  tuple, optional or enum whose parts are those or plain, without a user
  `copy` or `drop` block: `iron_lir_copy_is_retain`) is retained at entry
  (`$copy` of the parameter's slot, or `iron_rc_retain` for a handle) and
  let go before every return. A function whose bit is clear is unchanged.
- A parameter that is not held (a list, a map, an object whose copy is a
  clone or runs a block) is no longer private in the callee (`place_is_private`,
  `owned_vars`): an element or field read from it is kept by the #1522
  keep when a later operand runs code.
- Taking a hold and ending it (`$match_hold`, `$match_unhold`) set no
  bit: the end releases a value only when it was parked, and a value is
  parked by a release at the held place while the hold lasts, which is an
  instruction of the same function or of what it calls and sets the bit
  itself. Without this a function that lends an interface value to a
  reader would count as changing a place and hold its own parameters.
- A list or a map given by value to a function of the program is pinned by
  the caller (`operand_needs_hold`, `callee_runs`), and `prune_iter_pins`
  removes the pin when every instruction between pin and unpin is quiet by
  the bit above (`iter_instr_may_change_list`), which is stricter than the
  "may free" summary and knows the runtime list.
- The receiver of a method given by address that lies behind a handle read
  from a place (`g.item.rename()`): `emit_c.c` retains the handle for the
  call (`_rchold`), as `emit_rc_receiver_needs_pin` already decided for the
  `var` argument.
- rc pair elimination (`rcpe_instr_is_barrier`) treats every release as a
  barrier: the pair `retain p ... release p` of a held parameter is not
  redundant when a release in between is of another name of the same
  object.

Cost: a call of a function whose bit is clear generates the same code as
before. A function whose bit is set pays one retain and release per held
parameter per call (`tests/integration/operand_kept_cost.iron`,
`quiet_callee_*` and `kept_callee_*`), a call that lends it an interface
value or an enum from a place somebody else can reach pays a hold (two
short critical sections of the pin lock), and one that lends it another
value it does not hold pays the copy (`quiet_enum_*`, `kept_enum_*`,
`quiet_copy_*`, `kept_copy_*`). A function that calls a method through an
interface has its bit set, so lending it an interface value from such a
place always pays the hold (`kept_interface_callee_dispatches`).

No omission depends on the checker's result: the rule is known to be
incomplete, and `tests/integration/borrow_operand_gaps/` (programs the rule
accepts) are run built with `--borrow-check=strict` to show the keep is
still there.

What the keep does not cover is listed, fixture by fixture, in
`tests/integration/borrow_operands_unkept.txt`: an operand given by
address. The kinds the callee did not hold and the caller neither
pinned, held nor copied (the `kind` lines of that list until #2027) are
kept by what they own, below. A collection changed by the `drop` or
`copy` block of its elements (the `block` lines of that list until #2009)
is answered by the built-ins themselves, next.

**A built-in that runs the glue of its elements (#2009).** `clear`, the
free of a collection (an assignment, the end of its owner), `remove` and
`put` over a key on a map or a set, `xs[i] = v`, a copy, a slice,
`keys()` and `values()` run the `drop` or the `copy` glue of elements,
and that glue may run code of the program (`iron_lir_drop_runs_code`,
`iron_lir_copy_runs_code`: a block, the drop of an interface value or of
what a function value captured). The code reaches the collection under
its own name. The six `block` fixtures read freed memory in a default
build, and so did two things no fixture had: the assignment of the whole
list (`gds = [...]` while the block of an old element assigns `gds`),
which the checker accepts, and a block that only *reads* an element that
ended earlier in the same walk (`gds[0].h.s` with `h` a handle), which no
pin can answer. So the walks no longer leave a dead or a half-read
collection in reach:

| operation | what the generated code does | a block that changes the collection |
|---|---|---|
| `clear`, free, of a list in every representation (`emit_list_impl_lifecycle`, the nested, handle, optional and container lists of `emit_helpers.c`, the columns of `emit_object_soa_impl`, `Iron_SplitList_*_clear` / `_free`, the runtime's list of function values `Iron_List_Iron_Closure_*`) and of a map or a set (`IRON_HMAP_FUNCS`, `IRON_HSET_FUNCS`) | the storage is taken out of the collection first (`IRON_LIST_WALK_BEGIN`: the header is copied to `_walk` and the collection left empty, as `take()` leaves it), the glue runs on `_walk`, and `clear` gives the storage back | sees an empty collection; one that holds storage again when the walk is over stops the program (`IRON_LIST_WALK_END`, `iron_glue_changed_panic`: "collection changed while its elements were ending") |
| `remove`, `put` over a key (map, set), `xs[i] = v` on a list of interface values (`Iron_SplitList_*_set`) | the entry is moved out, the table or the list is brought to its new state, and the drop glue runs last, on the moved bytes (as `xs[i] = v` on any other list already did). The guard of a lent element is asked at the slot before the move (`IRON_LENT_GUARD_CHECK`), where the drop glue asked it | is an ordinary change: the program goes on |
| a copy of a list (`_clone`), a slice, a clone of a map or a set, `keys()`, `values()` | the storage the walk reads is read once and pinned for the walk (`iron_list_iter_pin`) when the copy glue may run code; each element is read where the collection keeps it right before its own glue runs (the columns and the lists of interface values copied all bytes first and fixed them up afterwards, which read what an element the block replaced had released) | stops at the change, with the pin's panic, as under a `for` loop |
| `xs.push(d)`, `d` a name whose copy runs a block | the copy counts as a later operand that runs code (`operand_scan`), so what the receiver's address goes through is pinned (#2008) | stops at the change |
| `clear` on a `shared Map` or `shared Set` | the handle is kept for the call, as for a call of code nobody sees: the block may let the last handle go | the old table is cleared and released |
| `clear` on a list of interface values that is (a part of) a list element or lies behind a second handle (`g[0].ifs.clear()`, `b.o.ifs.clear()`) | the list of the element is pinned and the object that holds the list is kept for the call, as the call of any method that may free already did for every other list (the emitter's path for lists of interface values left before those holds) | that ends the element or the object stops at the change, or ends the object after the call |

Pins are only taken where the glue may run code, so a list of numbers,
strings or plain objects pays nothing; the detach is a copy of the header
and costs the same for every element type. What a `drop` block reads of
the collection that is ending its value is now nothing, where it read
the elements still to come and, freed, the ones that had gone.

`tests/integration/glue_walk/matrix.py` (`test_glue_walk_matrix`) writes
one program for each kind of collection (a list of objects, of interface
values, of lists, of optionals, of handles, of enums, of function values,
in columns, in a field of a global object, in a field behind a handle, in
a field of a list element, in a field behind two handles; a map, a set,
each also behind a `shared` handle), each operation and each thing the block
does (replace, grow, clear, read the length, read an element, a near
miss): 668 programs, of which main at ab3f8ca3 reads freed memory in 191.
`outcomes.txt` records the 141 that stop; the checker rejects all 141
with `--borrow-check=strict`. Four cells are left for causes that are not
a walk (`KNOWN`): a handle read back from the value that was stored after
the release ran a block that assigned the global (#2804), and an
assignment to a field, which drops the old value where it lies, through a
handle the block lets go (#2805).

**What a value that is not copied owns (#2027).** A set, an optional
list, map or set, an object, tuple, optional, enum or fixed array that
owns a list or a table or holds an interface value, and an object with a
`copy` or `drop` block are lent as the bytes of the caller's place, like
every value, and none of the keeps above applied to them: a copy would
clone the list, an interface value is never copied implicitly, and a call
runs no block of the program. A callee that replaced the place, or
changed the value where it is, freed what its parameter named. Before
#2027 this was so for the callee's sake and for every other reason an
operand is kept (a later operand that runs code, a function value).

Such an operand is now kept by what it owns (`HOLD_LENT` in
`hir_to_lir.c`). `note_operand` stores the value the operation is given
in a slot of the operand's type (`__lent`) and calls `$lent_pin(slot)`;
`$lent_unpin(slot)` is emitted with the temporaries of the operation.
`emit_c.c` writes both as the walk of `emit_lent_value` over the slot,
the walk of "What a lent interface value owns" for any type:

- a `String`, a handle, a function value: retained, released;
- a list, a map, a set, the cell of a `Box`, of a large variant and of a
  boxed enum payload: pinned, unpinned;
- through objects, tuples, optionals, bounded vectors and fixed arrays,
  enums (by tag) and interface values held by value (by tag,
  `Iron_<Iface>_lent_pin`). A `Mutex`, `RWLock`, `Channel` or
  `FileHandle` is skipped.

The walk at the end is over the same bytes as the walk at the start, so
the same pointers are let go whatever the place holds by then. Nothing is
copied, no `copy` block runs, and a `drop` block runs only where the
program replaces the value. What follows for a program:

- a change that only releases counted parts goes on, and the operation
  reads the parts it was given: `g.tag = ...`, `g = Tok(9)` for an object
  that owns strings and has a `copy` or a `drop` block, an element
  replaced where it is, an object in an element of a list that grows
  (`kept_lent_parts.iron`);
- a change that frees or moves a buffer the value owns stops the program
  with the pin's panic, as it does for a list lent by itself (#2007):
  replacing or clearing the place, growing a list or a table of the value
  past its capacity (`stopped_lent_*.iron`). main's compiler ran each of
  these and read freed memory.

When (`operand_needs_hold_for`): the conditions of a held place. A later
operand that runs code, a function value among the operands, a callee
that is one, and a callee that is code of the program; never for a
private place unless a later operand names it or the callee is given the
address of a place it may lie in (#2542, below). A value that may be copied implicitly and whose copy or
drop runs a block of the program is kept this way only for the callee's
sake (`HOLD_PARTS`): beside a later operand that runs code or a function
value it is still kept by the copy of a `val` binding (#1522), which runs
the block, as before. Before #2027 such a value with a `drop` block and
no `copy` block was copied for the callee's sake, and the block ran on
the copy at every call of a function that changes a place
(`kept_lent_parts.iron`, `res_noted`).

The receiver of a `readonly` method is given the value and is kept like
an argument. A `for` variable is kept as the element it copied (#2136),
from the bytes of the variable.

The later-operand side (#2165). `m.add(wipe(m.shape))`, where `add` is
given the value of `m` and `wipe` assigns `null` to the field through a
`var` parameter (or the argument is `m.shape.take()`, #1473, which is
that write), read the bytes of `m` taken before `wipe` freed what they
name. The keep above covers it: the receiver and every argument of these
kinds are kept beside a later operand that runs code and beside a
function value, and the program stops in `wipe` when the value owns a
buffer and goes on with the parts it was given when it owns counted parts
only. Guarded by `compile_fail/borrow/operand_parts_*` (rejected with
E0377 in the three modes), `operand_kept/stopped_parts_*` and
`kept_parts_values` (default build, under valgrind),
`quiet_parts_*` and `kept_parts_*` in `operand_kept_cost.iron`, the
generated area `partsheld` (`prog_fuzz_borrow_partsheld`, seeds 1-200
under valgrind: the operand as an argument, as a receiver and beside a
function value; the change by a closure or through a `var` parameter; in
a local, a global, a field, an element), and
`take_place/cases/receiver_then_write`, which is run again.

A parameter handed on (`place_is_kept_parameter`). A function is lent
the bytes of the caller's place, and the caller keeps what they own for
the whole call wherever the function may change a place that is not its
own. A value of this kind that the function reads from such a parameter
(the parameter itself, or a part reached through fields only) owns a
subset of those parts, so handing it on to another function takes no
second keep: it counts as private, and like a private place it is still
kept beside a later operand that runs code and names the binding. This
is the assumption the callee already makes for an enum parameter whose
place the caller holds (#2050). Without it a function that hands its
parameter down a recursion pays the walk at every level: the tree
builder of `json.iron` (`read_value` and `read_container`, which hand
on a `JsonTape` of three lists and a String) made
`tests/benchmarks/problems/json_vector_dom` cost 641,656,289
instructions where main costs 488,308,678; with the rule it costs
488,484,833 (callgrind, release build). It does not apply to the
parameter of a lambda, which a built-in stage over a list of the
caller's own runs without a call of the program ("A stage of a list
pipeline", below), to `self`, or to a path through an element, a handle
or a pointer, which the caller's walk does not follow.

Taken out again by `prune_iter_pins`, with the fact that removes the pin
of a lent list: every instruction between `$lent_pin` and `$lent_unpin`
is quiet by the bit of `shared_change.c`. Neither call sets the bit or
counts as a free in a summary: the end releases exactly what the start
retained, so a part is freed there only when the place let its own count
go in between, and that release is counted where it happens.

Cost (`operand_kept_cost.iron`, `quiet_lent_*` and `kept_lent_*`): none
where the callee changes no place that is not its own or the place is
private; else one retain and release for each counted part and one pin
and unpin for each buffer the value owns by value, at every such call.
In instructions for 20,000 calls from a global (callgrind, release
build, main and then with the keep): an object with two lists and a
String lent to a function that assigns a global String 1,321,253 and
5,402,081 (204 a call: about 75 for a pin and its unpin); the same as
the receiver of a `readonly` method 1,301,287 and 5,382,115; a set
782,476 and 2,263,303; an optional list 842,499 and 2,443,324. Lent to
a function that only reads, 221,254 and 221,852, and from a local of
the caller, 147,090,211 and 147,090,809: the same for every call (the
598 are spent once, before `main`).
A summary that says which types a function may free, in place of the
one bit, would take the keep out of more calls; it is not written.

`tests/integration/lent_parts/matrix.py` writes one program for every
kind of such a value (18), place it is read from (a global, a field, an
element of a list, a `for` variable, a field behind a handle), route by
which the place is changed (the callee, a function it calls, a function
it hands its parameter on to down a recursion, a function value in an
object, a later operand, a function value operand, a `readonly` method)
and change (the place replaced, the list around it replaced or grown,
the value changed where it is, another place replaced): 2,670 programs,
each built in the default mode and run under valgrind. With main's
compiler 1,120 of them read freed memory and 42 run a `drop` block for
a call that only lends the value; with the keep none does either (1,308
run and print what the callee was lent, 1,362 are stopped by a pin).
The suite runs one program in seven (`test_lent_parts_matrix`).

Not covered: an operand
given by address and a collection changed by the block of its elements.
`borrow_operands_unkept.txt` has one line left, the value lent beside a
writable view of the list it is an element of (#2426).

**A value lent beside the place it lies in, given by address (#2542).**
`xs[0].absorb(xs[0])`, `own.e.absorb(own.e.items)`, `cl(o.c, o)` with a
`var` parameter: one operand is given by address and another is the same
place, a part of it or what it lies in, lent by value. The callee changes
the place through the address and then reads what it was lent. Three
things let a default build read freed memory there; each is one question
`operand_needs_hold_for` and `note_operand` asked wrongly.

- *A private place is not private to a callee that is given its
  address.* A value kept by a pin (a list, a map, what a value owns:
  `HOLD_PIN`, `HOLD_MAP`, `HOLD_LENT`) read from a part of a local of the
  function was not kept for the callee's sake, since no callee reaches a
  local, and the rule for an operand given by address left the pins out
  (a pin stops the callee's own change of the list). The same call on a
  global was pinned and stopped. Now an operand given by address that may
  overlap (`places_may_overlap`) makes the place count as reached
  (`reached`): it is kept exactly as it is when it is read from a global,
  and `prune_iter_pins` takes the keep out where the callee is quiet. A
  callee that replaces a counted part goes on and reads the part it was
  given; one that grows, replaces or clears a buffer the value owns stops
  at the pin. A parameter the caller keeps, handed on
  (`place_is_kept_parameter`), is not asked again: the caller's keep now
  covers this case too, which the rule assumed. This closes
  `operand_lent_beside_owner_by_address` of
  `borrow_operands_unkept.txt`.
- *What `get` of a list lends is the element.* `xs.get(i)` and
  `xs.get_unchecked(i)` of a list whose elements lend (an interface value
  or a `nocopy` part in them, manual 6.8) is a method call in the HIR, and
  the questions above are asked of places: `xs[0].swap(xs.get(0).h)` held
  nothing because an interface value in what a getter lends "has no
  address", and `places_may_overlap` took `xs.get(0)` for a place that is
  not private beside the private `xs[0]`. Where the element has a `nocopy`
  part and no interface value the argument was worse: `Iron_List_<T>_get`
  returns the bytes, and a parameter that borrows was given the address
  of that second set of bytes. `argument_lent_place` rewrites each such
  `get` on the way to an argument of a call or of a method call into the
  element `xs[i]` (`IronHIR_Expr.index.unchecked` keeps the bounds check
  of the method that was written; the index is evaluated once), so the
  argument is kept, held, pinned and lent as the element is. Only where
  the list is read from a place: an element of a temporary list is kept
  by the getter. The receiver of a method is rewritten where that changes
  nothing in the generated C (the element holds an interface value, or
  the method is `get_unchecked`); a receiver that is `get` of an element
  with a `nocopy` part and no interface value is still handed to a
  method that changes it as a copy of the bytes (#1832), and for the
  comparison with the other operands it is taken as the element it
  stands for, since the copy names the same buffers.
- *A value read as a copy that has no address.* What `get` of a map
  lends is copied out of the table (`__hash.lend`; the table is pinned
  for the statement), and the address of an element of a list laid out
  in columns is that of a copy of its row. A value with a `nocopy` part
  and an interface value in such a copy had no keep (`hold_kind` says
  "lent where it lies", `operand_hold_kind` "no address to hold").
  `operand_keep_kind` keeps such an operand by what the copy owns
  (`HOLD_LENT`, `operand_read_as_copy`: the value or a part in its
  bytes), for operands only: the round of a loop and the subject of a
  match ask `operand_hold_kind` as before. So `m.get(k).eat(m.get(k))`,
  the program of the issue, stops where `eat` grows the list, and
  `ss[0].absorb(ss[0])` on a `layout: soa` list reads the `String` it
  was given. Once the receiver is the value in the table (#1832) the
  argument can be lent there as well; until then a callee reads a
  `String` the method replaced as it was at the call.

`tests/integration/operand_beside_address/matrix.py` writes the kinds of
value (12: with a `nocopy` part, owning a list, a list of interface
values, Strings, a map, with a `drop` block, and the parts of the object
given by address: a list, a String, an object, an interface value, a
map) by the places and the two ways each operand reaches it (13: a local,
a global, a field, behind a handle, an element by subscript and by `get`
in the four pairs, an element of a global list, a value of a map, an
element of a list in columns by subscript and by `get`, a value bound
with `heap`) by the callee (a method, a function with a `var` parameter)
by the change: 851 programs, each built in the default mode and run under
valgrind. Built by main (2d856f45) 170 read freed memory; with this
change 20 do, and `held()` in the script names the open issue of each
and fails when one ends another way: 10 with a receiver that is `get` of
an element with a `nocopy` part and no interface value (#1832; with this
change on the branch of #1832, a38bf798, none of them reads freed
memory), 10 with a value bound with `heap` (the binding is its handle and
nothing was kept for it; closed by #2580, which reads the object through
the handle and keeps it). 12 more do not compile (#2358, an
interface field in a list in columns). No program that ran to its end
built by main is stopped: 108 of the 150 now stop at the pin and 42 run.
The suite runs one program in nine
(`test_operand_beside_address_matrix`). Fixtures:
`compile_fail/borrow/operand_{map_value,get,element}_beside_receiver`
(the three programs of the issue, `E0377` in the three modes),
`operand_kept/stopped_lent_beside_receiver`,
`stopped_lent_map_value_beside_receiver` and `kept_lent_get_argument`.
What `get` lends at a computed index, given as an argument, is the
element too, so the guard of #2390 names it: the program that made #2580
`P0` stops ("a part of a value that is in use was released").

**A stage of a list pipeline (#2266).** `xs.forEach(f)`, `xs.map(f)`,
`xs.filter(f)` and `xs.reduce(init, f)` reach the emitter as one call
(`Iron_List_<T>_forEach` and the like), which it writes as a loop that
hands `f` the bytes of each element. No call of the program is made, so
none of the keeps above was taken: the list was pinned as the receiver
of a reading call, which stops a change of the list, and a function that
replaced the element it was handed where it is (`xs[0] = ...`, in the
lambda or in anything it calls) freed what its parameter named. That was
so for every kind the function does not hold itself: an element that is
a list, a map or a set, an interface value, an enum whose copy is not a
retain, and a value kept by what it owns. A function of the program
given by name was no better off for a kind whose place is held: the
stage runs the thunk `__fnref_<name>`, whose ordinary call holds the
thunk's own parameter, not the element.

Such a stage is now lowered as the loop it stands for
(`lower_list_stage_loop` in `hir_to_lir.c`):

    for el in xs { f(el) }                         forEach
    for el in xs { out.push(f(el)) }               map
    for el in xs { if f(el) { out.push(xs[at]) } } filter
    for el in xs { acc = f(acc, el) }              reduce

It is built as HIR (a `for` statement over the list, a call of the
function value with the loop variable as its operand) and lowered by
`lower_stmt`, so the element is kept exactly as the variable of a `for`
loop lent to a call of a function value is (`for_element_note`,
`operand_keep_place`): by its kind, on the element, with the list pinned
for the loop, and with every keep pruned again where the function
changes nothing. Whatever a later change makes of that keep holds for a
stage as well.

- When (`list_stage_needs_loop`): the method is one of the four and is
  given a function; the element is of a kind the caller keeps
  (`stage_element_is_kept_by_caller`: not `HOLD_NONE`, not `HOLD_RC`, not
  a `HOLD_COPY` whose copy is a retain, which the function run holds
  itself, #2007); and the list is a place that is not private
  (`place_is_private`). A temporary (the later stages of a chain,
  `make().map(f)`) and a list only this function can reach stay with the
  emitter's loop, and with fusion: no function value can name their
  elements.
- The operands keep their order: the list is read first and held while
  the arguments run, as for every reading call (#1522). The loop goes
  over that value. For a list that grows it does so through a binding
  that is not private (`__stage_list`), which is what a `for` loop over a
  list another name can reach does with `__for_list`: each round reads
  its element in the pinned buffer, and the element is kept for the call
  by its kind.
- A fixed array or a bounded vector is its elements, and a loop over one
  reads a copy of the bytes: a later round would read an element that an
  earlier round replaced, which was the second half of #2136 for a `for`
  loop (closed since: "The copy a loop over an array owns"). main kept the array as the receiver of the call (a copy that ran
  the `copy` and `drop` blocks of its elements, or the walk of a value
  that is not copied), which the loop must not fall behind. So the stage
  keeps everything the bytes it read own for as long as it runs
  (`HOLD_PARTS` for the receiver: the walk of #2027, counted parts
  retained and buffers pinned, no block run) and loops over those bytes
  as its own (`__stage_bytes`, a private binding: no keep per call). A
  function that replaces any element of the array, the one it was handed
  or another, reads what the stage was given when the element owns
  counted parts only, and is stopped by the pin when the replacement
  frees a buffer.
- The function value is read once and, when it is read from a place,
  retained for the whole loop.
- `map` pushes the result of the call, which moves in. `filter` keeps a
  copy of the element as it is after the call, read where it lies
  (`xs[at]`, with a counter of the loop's own; `$stage_kept`, or `copy()`
  for an element that is a list): the loop variable is the bytes the
  function was handed, whose keep ended with the call. The emitter's
  loop read the element again as well. `xs` there is the value the stage
  read at the start, in its pinned buffer, never the place read again:
  the function may change what the path to the list reads (`grid[gi]`
  after `gi = 1`), and the elements kept are those tested. Over a
  bounded vector the variable is good for the whole stage and is what is
  copied.
- `reduce` starts from a copy of the start value with an owner of its own
  and assigns the accumulator, which ends the one it replaces. A list
  read from a place is copied with `copy()`: a copy for a new owner of a
  list is the same buffer, and the first assignment would free the list
  of the place (`kept_stage_operands.iron`). A temporary start value is
  moved in. The call that is not lowered as a loop takes its start value
  the same way (`lower_list_stage_start`): it was given the value as an
  operand, the emitter copied it into the accumulator and the caller
  dropped the temporary after the call, so the drop block of the one
  start value ran twice (#2616, `tests/integration/reduce_start`). The
  helper also converts the start value to the accumulator's type, `T` to
  `T?` and an object to an interface, after the copy: the emitter's loop
  initialised the accumulator with the value as written, which did not
  compile (#2378).
- The result is read from a slot of the loop (`__stage_out`,
  `__stage_acc`) that no scope drops: it is the value of the call, owned
  by whatever takes it, as the result of the emitter's loop is.

Taken out again. The keeps of the loop are those of any `for` loop, and
are pruned by the passes that prune those (`prune_iter_pins`,
`prune_match_holds`, `iron_lir_hold_lent_params`). Two facts make that
work for a stage, where the call is of a function value:

- `iter_instr_may_change_list` takes a call of a function value that the
  function made right there (the callee is a `MAKE_CLOSURE` of this
  function: a lambda written at the stage, the thunk of a function given
  by name) to change what the lambda's body changes, by the body's own
  entry in the summaries. Before, every call of a function value counted
  as a change, and the emitter's stage was let through by
  `list_stage_is_quiet`, which asks the same of the same lambda. This
  also prunes the keeps around `f(x)` in a function that made `f`
  itself, wherever the value reaches the call without a slot in between.
- the copy of an element that is copied (an enum whose copy makes another
  value, read from a list) is made for the sake of that one lambda
  (`stage_callee`, `HOLD_FOR_CALLEE`), and `iron_lir_hold_lent_params`
  removes it where the lambda changes no place that is not its own.

A lambda bound to a `val` and given by that name is read from the
binding's slot, and neither fact applies: the element is kept although
the lambda changes nothing (`kept_stage_bound_lambda` in
`operand_kept_cost.iron`).

Cost (callgrind, release build, a global list of 100 elements, the stage
run 2,000 times; main and then with the change). An object that owns a
list and a String, a lambda that reads: `forEach` 4,899,964 and
3,500,539, `map` 11,827,494 and 11,954,097, `filter` (200 times)
14,590,905 and 14,703,092, `reduce` 5,105,964 and 3,500,554. The same
with a lambda that assigns a global String: `forEach` 14,499,964 and
39,422,554 (125 instructions an element: a pin and its unpin for the
list, a retain and a release for the String). A recursive enum, a
lambda that reads: 6,499,964 and 7,706,543; one that assigns a global:
11,701,042 and 118,215,963, which is the copy of the element for every
call (#2196: an enum read from a list is copied, not held). A chain
that starts with such a stage is no longer fused with it (manual 9.3.2).

What a program sees, over a list: a function that replaces the element
it was handed reads what it was handed when the element owns counted
parts only or is an interface value or an enum (the place is held and
the old value is released after the call), and is stopped by the pin's
panic when the replacement would free a buffer the element owns (a
list, a map, a set: by itself or in an object, an optional, an enum or a
fixed array). No `copy` and no `drop` block runs for the stage: an
element whose copy or drop runs one is kept by what it owns
(`stage_operand` in `operand_needs_hold_for`), where any other call of
a function value still makes the copy of a `val` binding (#1522). No
verdict of `ironc check` changes: the checker already rejects these
programs where it is on (E0377, "the function called is held to the
same rule").

**An element with an interface value that has a nocopy implementor
(#2623).** `stage_element_is_kept_by_caller` asked `hold_kind`, which
gives no keep to a value with a part that is never copied: such an
operand is lent where it lies. That is true of a `Box`, a lock, a
channel, a file or a `nocopy` object in the element's own bytes: the
parameter of the function is then a pointer (`iron_type_lent_part`) and
the function is handed the address of the element in the list (kept by
what it owns when all it has of the kind is a `Box`, #2319; guarded for
the call when the part is one whose release runs code, #2390). It is
not true of an element
whose only such part is an interface value one of whose declared
implementors is or holds one (`iron_type_nocopy_part` counts the
interface, `iron_type_lent_part` leaves interfaces out: an interface
parameter stays a value): the function is handed the bytes, nothing
kept them, and a function value the function ran that replaced the
element, or the interface value in it, left the parameter naming freed
memory, in a program every mode accepts (the checker does not follow a
function value read out of a field, #1740). Whether the implementor is
ever constructed makes no difference: the declaration decides the type.

Such a stage is now lowered as its loop as well
(`stage_element_kept_for_round`: `hold_kind` gives no keep, the element
is not lent by address, and `round_keeps_nocopy` says the round keeps
it). The call of the function in that loop has no operand keep to take,
so the loop is not exempted from the keep of its round, as the loop of
every other stage is (`stage_loop` in the lowering of `for`): the
variable is kept by `keep_for_round` exactly as the variable of
`for x in xs` is since #2360 and #2381, by what the element owns, with
the places of its interface values held for the round (#2326). Where
that keep has none to give (a part the walk of the round does not
reach, `ROUND_PARTS_UNREACHED`), the stage has none either, as the
`for` loop has none.

- A fixed array or a bounded vector (`stage_array_kept_whole`): an
  array is its elements, so nothing in it is lent where it lies. Both
  loops read a copy of the bytes: the emitter's loop lent a function the
  address of an element in that copy, and the loop of the stage read its
  variable out of it. `hold_kind` of the array gives no keep when any
  part of an element is never copied, so `HOLD_PARTS` did nothing and
  nothing kept what the copy named. That is every array whose elements
  hold such an interface value, are one (each round held the place of
  its own element only, so replacing a later element left its round a
  freed value), hold one beside a `Box` of their own, or hold a lock, a
  channel or a `nocopy` object without any interface value: all of them
  read freed memory when a function replaced an element. The stage is
  now lowered as its loop for every such array and takes the keep
  itself: `$lent_pin` on the bytes it read (the walk of
  `emit_lent_stmt`, which reaches every part since #2360 and #2381), in
  a slot that the loop then goes over as a local of the stage. The loop
  reads the slot and not the value that was stored in it, because the
  emitter renders a read of an element of a loaded array as a read of
  the place when the element is lent by its address, and the place may
  have been written, or freed with the object behind a `shared` handle
  that holds the array. Where an interface value in the bytes can lie
  behind a pointer the keep is the one that copies that cell for the
  slot (#2088).
  The keep lasts for the stage, not for a round, so a function that
  replaces an element after it has read its parameter for the last time
  stops at the pin when the element or an implementor in it holds a
  `Box` (the cell is pinned), where a list goes on: that is what an
  array of elements that own a list has done since #2266. Before, such
  a program ran when the replacement came after the last read and read
  freed memory when it came before
  (`stopped_stage_array_of_interface.iron`,
  `stopped_stage_array_interface_beside_box.iron`).
  The guard of #2390 is taken beside the keep, as before: the operand
  of such an array has one where a part of an element is released by
  code (a lock, a channel, a `nocopy` object, an object with a `drop`
  block, an implementor that is or holds one), and replacing that part
  in the place stops the program ("a part of a value that is in use was
  released"). The guard alone left what it does not watch: a `String`
  beside the lock, the object that holds the array replaced behind a
  `shared` handle (the function read the freed object), and every part
  of an element whose implementors release nothing by code, which has
  no guard at all (`kept_stage_array_nocopy_parts.iron`). A `for` loop
  over such an array is not changed here: its variable still reads the
  copy that nothing keeps (#2136, #2398).
  One kind of program that ran before is stopped now: over an array of
  interface values, or of elements that hold one beside a lock, each
  round held the place of the interface value it was handed, so a
  function that replaced it went on (and one that replaced a later
  element read freed memory); with an implementor that holds a `Box`
  the cell is now pinned for the stage. 15 of the 4,563 programs of the
  new matrix kinds are of this kind (#2670). Keeping the place of every
  element for the stage, or reading each element where it lies as a
  list does, would let them run; both need the loop over an array to
  read its elements in place, which is the open question of #2136.
- The start value of a `reduce` (the same loop, #2266): a handle read
  from a binding was stored in the accumulator without a count, the
  first round released it when the result replaced it, and the binding
  released it again. It takes a count as a `var` does
  (`rc_expr_transfers_ownership`). This was reachable on main for every
  stage that was the loop already (a list of objects that hold an
  interface value) and became reachable for the kinds above
  (`kept_stage_reduce_handle.iron`).
- `filter` over such a list is rejected (E0286: the element cannot be
  copied), as before.
- Taken out again: `iron_lir_prune_round_keeps` asked
  `iron_lir_instr_changes_shared` about every instruction of the round,
  for which a call of a function value is always a change, so the keep
  of the round of a stage would never have been removed. It now takes
  the call of a function value made right there (a `MAKE_CLOSURE` of
  this function: the lambda written at the stage, the thunk of a
  function given by name) to change what the body of that lambda
  changes, by its entry in the table
  (`round_made_function_changes_nothing`), which is what
  `iter_instr_may_change_list` does for the other keeps. The same holds
  for `f(x)` in the round of any `for` loop of a function that made `f`
  itself. A function that calls a method through an interface is taken
  to change a place, as everywhere (`quiet_stage_latch_*` and
  `kept_stage_latch_*` in `operand_kept_cost.iron`).

What a program sees: the function reads the element it was handed; what
was replaced is released when the round is over. An element that also
owns a list, a map or a set, and an array whose elements own the cell
of a `Box`, stop at the pin when the replacement would free the buffer
or the cell (`stopped_stage_nocopy_implementor_array.iron`). Of the
4,563 programs the twenty `gate_*` and `part_*` kinds add to
`tests/integration/stage_keep/matrix.py`, 813 read freed memory before
(2,472 ran to the end, 876 were stopped by a pin and 402 by the guard
of #2390); now 3,057 run to the end, 1,056 are stopped by a pin and 450
by the guard, and 15 that ran to the end before are stopped by a pin
(above). No verdict of `ironc check` changes.

**The function a stage runs (#2377).** The loop above retains the
function value for as long as it runs. The emitter's loop, which every
other stage still is (an element the function holds itself or that owns
nothing, a list only one name reaches, a temporary), did not: it read
`.fn` once and `.env` from the operand in every round, and the operand
was the read of the place, which the emitter writes where it is used.
With `var f: func(Int) -> Int` in a global, a function that assigned `f`
while `xs.map(f)` ran it released its own environment (what it had
captured) in the first round, and every later round called the old code
with the environment of the new function. That was so for every element
type and for `forEach`, `filter` and `reduce` alike.

The collection call now keeps the operand (`lower_expr`, the argument
loop of a list method in `hir_to_lir.c`): the argument of a stage that
is its function (`list_stage_function_arg`), when it is a place that is
not private (`place_is_private`), is noted with `HOLD_YES`, which for a
function value is a retain before the stage and a release after it. The
retained value is a value of the function with a name of its own, so the
emitter's loop reads both halves from it. The condition is the one
`lower_list_stage_loop` uses. A parameter counts as such a place: the
caller's place may be the one that is assigned. A lambda written at the
stage, a function of the program given by name, the result of a call and
a local that no closure shares are not kept
(`quiet_stage_function_*` and `kept_stage_function_*` in
`operand_kept_cost.iron`). Nothing prunes this keep: the stage runs a
function value, and what that does is not known where the stage is.

`stage_keep/matrix.py` writes the programs (form `held`, change
`function`: every element kind, stage and place of the list, a function
read from a global that captured a string and replaces the global in
its first round): 806 programs, of which 158 read freed memory on main
(the 648 others are lowered as the loop) and none does now.
`operand_kept/kept_stage_function.iron` has the places a function is
read from (a global, a field, the object replaced, `self`, a field
behind a handle, an element of a list, the list cleared, a `var`
parameter, a local the function shares) and
`compile_fail/borrow/operand_stage_function_replaced.iron` the program
of the issue. No verdict of `ironc check` changes.

`tests/integration/stage_keep/matrix.py` writes one program for every
element kind (the 18 of the lent matrix, a list, a map, a recursive
enum, an interface value with small and with large implementors, an
optional one, and a String and an object of strings as controls), stage,
form of the function (a lambda, a function by name, a function value in
a binding), place of the list (a global, a field, a field behind a
handle, a parameter, the variable of a `for` loop over a list of lists,
a local the lambda shares, a global fixed array, a global bounded
vector) and change (the element
handed over replaced, the next one replaced, the list replaced or grown,
the element changed where it is, another place replaced, nothing), each
built in the default mode and run under valgrind: 6,771 programs. With
main's compiler (134b9157) 1,554 of them read freed memory, 60 run a
`copy` or `drop` block for the stage and 57 do not build (a stage on a
fixed array or a bounded vector of interface values, #2378); with the
loop none does: 3,761 run to the end and 3,010 are stopped by a pin. Of
those stopped, 247 ran to the end on main without a memory error, all
with a set or a map as the element or in it, replaced or grown by the
function that holds it: the header the function was handed went stale
and happened to be read from memory that was still there. An ordinary
call that is lent such an element stops the same way (#2027). The suite
runs one program in seventeen (`test_stage_keep_matrix`).

Not covered: an element that holds a lock, a channel or a file, which
no operand keep covers; the function value of a stage that stays with
the emitter's loop (every other element kind, a private list), read from
a place the function assigns (#2377: the loop here retains it, the
emitter's does not).

**A value with an interface value that has a nocopy implementor, lent
by value (#2431, #2576).** `hold_kind` gave no keep to any value with a
part that is never copied. For a value that holds a `Box`, a lock, a
channel, a file or a `nocopy` object in its own bytes that is right: its
parameter is a pointer to the caller's place. A value whose only such
part is an interface value one of whose declared implementors is or holds
a `nocopy` object is given as its bytes (the case #2623 met in a stage),
so the callee read a copy of bytes whose list, String or cell the callee
itself, a function it called or a function value it ran had freed: a read
of freed memory in a default build of a program `ironc check` accepts
(`--borrow-check=on` rejects the call, E0377). The guard of #2390 was all
such an operand had, and the emitter takes it out when no implementor
with such a part is built.

- *An object, a tuple, an optional, a fixed array or a bounded vector* of
  this kind is kept by what it owns (`HOLD_LENT`, `$lent_pin`), exactly as
  one whose interface has no such implementor (#2027): counts retained,
  buffers and cells pinned, so a change that frees one stops at the pin.
  The guard of #2390 stays beside the keep (`operand_needs_hold_for`
  takes it wherever it did before, also beside an operand given by
  address): a part with a `drop` block, a lock or a channel released in
  the place stops the program before the block runs. The emitter records,
  under the key of that guard, the implementor each interface value in
  the place keeps inline (`emit_copy_guard_value`, the walk of
  `emit_lent_stmt` over the place; `iron_lent_copy_guard`), so a method
  that changes its receiver, of a type that is or holds a `nocopy` object,
  stops the program when the receiver lies there
  (`IRON_LENT_CHANGE_CHECK`, #2391): the callee reads a second set of
  bytes of that object and would read it as it was. An implementor kept
  behind a pointer is outside the bytes recorded, and one without a
  `nocopy` object has no check in its methods.
- *An enum* of this kind read from a place with one address is held by
  its place (`HOLD_PLACE`) like any enum whose copy makes another value
  (#2050): a payload is changed only by giving the place another value
  (E0235), which parks the old one until the call returns. Its `drop`
  blocks run then, as for an interface value assigned as a whole under a
  call. Its parameter is the callee's own for the call, so a type match
  on a part of it is lent the value and a `nocopy` object in it is
  dropped once (the enum case of #2433). An enum read from an element of
  a list is kept by what it owns, as before for one that owns a list.
- The stage of a list goes on keeping such an element for the round
  (#2623 above; `hold_nocopy_behind_interface` asks what `hold_kind ==
  HOLD_NONE` asked there).
- A parameter of this kind is one the caller keeps
  (`place_is_kept_parameter`): handed on to another function it takes no
  second keep. The parameter of a function value is not.

What a program pays: one that replaces such an object while a call reads
it, and whose callee read nothing of the old value afterwards, ran before
and now stops at the pin, as the same program without the `nocopy`
implementor does (`stopped_lent_nocopy_implementor_type_match.iron`, which
was half of a fixture that ran). Fixtures:
`operand_kept/{stopped,changed,released,kept}_lent_nocopy_implementor*`,
the `nocopy_impl_*` kinds of `lent_parts/matrix.py`.

**A value that owns a `Box` (#2319, triage of 2026-12-18).** A `Box` is
`nocopy`, so a value that owns one is not copied for a call and its
parameter takes a pointer (`iron_type_lent_part`, `const T *` in the C).
The pointer was to the caller's place, for every reason an operand is
kept or not, so the callee read what a function value it runs, the callee
itself or a later operand of the call wrote there: `read(b, func() {
b.set(2) })` returned 2 where an object that owns no `Box` returns 1, and
a default build and the checker modes accept the program. Every method of
such a type takes `self` by pointer (`is_mut_receiver_method`), a method
that does not change its receiver included, so the receiver did the same.
By the decisions on #2032 and #2088 the operation reads the value as it
was when the operand was evaluated.

- Which values (`iron_lir_lent_by_copy` in `shared_change.c`): a parameter
  borrows the value, and everything it holds by value is a part the keep
  of a lent value answers for: plain bytes, a `String`, a function value
  or a handle (retained), a list, a map, a set or the cell of a `Box`
  (pinned). Not a value that holds a lock, a channel, a file, an object
  declared `nocopy`, an object with a `copy` or a `drop` block or an
  interface value: a second set of bytes of such a part is what #2320 is
  about, and that value is lent as a guarded copy (#2420, below).
- How: `hold_kind` answers `HOLD_LENT`, so the operand is kept by what it
  owns (above) under the conditions of `operand_needs_hold_for`, and the
  keep yields the bytes: `$lent_pin(slot, value)` with a result, the form
  #2088 gave a value that holds an interface value. `note_operand` gives
  the result to a parameter that takes an address, and the emitter passes
  the address of the kept bytes (`emit_lent_value_takes`). The receiver of
  a method that does not change it (`IronHIR_Func.is_lent_receiver_method`,
  set where `is_mut_receiver_method` is set only because of the type) goes
  the same way in the method call path; where no keep is needed it is
  given the place as before.
- When, beyond the conditions of a pin: any write of the place counts,
  not only one that frees what the value owns. So the keep is also taken
  beside an operand given by address that may overlap (`f(o.inner, o)`
  with `var o`: the callee writes a number through the address), and for
  the callee's sake when the operand is a view (the payload an arm reads
  in place), which the hold of the viewed place does not answer.
- Taken out again by `prune_iter_pins` only where nothing between the keep
  and its end writes a place the value may lie in
  (`lent_copy_may_be_written`): a second table of `shared_change.c`,
  `iron_lir_shared_write_compute`, is the table of #2007 with every store
  to a place that is not the function's own counted, a number included
  (`bump_global(g)` where the function does `g.set(x.n + 1)` frees nothing
  and is quiet for a pin). It is computed only for a module that has such
  a keep. Where the keep is removed the callee is given the place again.
- A parameter of this kind is one the caller keeps
  (`place_is_kept_parameter`): what it points at is the kept bytes, or a
  place nothing writes during the call, so handing it on takes no second
  keep.
- The variable of a `for` loop (`of_element` in `note_operand`) is given
  as the kept bytes whether or not the keep stays. The variable has the
  bytes of its round, and the optimizer may render a read of it as a read
  of the element where the list keeps it: with main's compiler
  `for x in gxs { gxs[0].set(9)  q(x) }` over a global list gave `q` 9
  where `x.n` in the same body is 1.
- The cell of the `Box` is pinned from the kept bytes, so replacing or
  freeing the `Box`, or assigning the variable, the field, the element or
  the optional that holds the value, stops the program with the pin's
  panic (`stopped_lent_box_*`); main went on and the callee read the new
  value. The checker rejects each of these with E0377.

Evidence: `operand_kept/kept_lent_box_value` (an argument, the receiver,
a `String` of the value, a nested object, a field, an element of a list
and of a fixed array, an optional in an object, a parameter handed down a
recursion, a global the callee changes itself, a `for` variable: 13 of
its 16 lines differ built by main's compiler, 33e88430), three `stopped_lent_box_*`
programs, and the generated area `boxheld` (`prog_fuzz_borrow_boxheld`,
seeds 1-200 under valgrind: the programs of `partsheld` with an object
that also owns a `Box`, a number written where it is and the `Box`
replaced).

The receiver behind a handle or a pointer (#2419). The keep asked about
the type of the receiver expression, so for `h.read(f)` through a `shared`
handle or a `*T` pointer it kept the handle and the method was given the
address the handle holds: it read what a function value it ran, a later
argument or the method itself left there (`handle, boxed: 2`). A `heap` or
an arena binding has the type of its value and is lowered to its handle,
and `note_operand` kept nothing for it, as a receiver or as an argument;
and `T.m(x)` took the path of a method that changes its receiver, which
gives the place.

- The object behind the handle is an operand of its own
  (`receiver_behind_handle`, the method call in `lower_expr`): after the
  handle is lowered and kept as before (a retain where a later operand or
  the callee may replace it), the place analysis is asked about a
  dereference of the receiver expression, which is never private. Where
  it is kept the object is read through the handle (`PTR_LOAD`, with the
  generation check of a checked pointer and none for a `shared` handle),
  the bytes go into the slot that is kept and the method is given their
  address. What keeps the handle is released after the keep of the
  object ends: the last release of the handle frees the cell of the
  `Box`, which is pinned until then.
- The generated code retains a handle read from a field, an element, a
  global or a shared variable around a call that is given it as the
  address of its receiver (`emit_rc_receiver_needs_pin`), and pins the
  generation of a pointer or a `heap` binding there. A call that is given
  the kept bytes has neither: a handle that only the method itself could
  replace (`g.poked()` where `poked` assigns `g`) is retained where the
  object is kept, until the keep has ended (`handle_read_from_shared_place`,
  `for_kept_receiver`; `kept_lent_box_receiver_handle_replaced_by_callee`),
  and the pair goes with the keep where that is removed. The pin of a
  generation is not replaced: a method that reads kept bytes does not
  need its receiver to outlive the call, so an arena that is reset while
  it runs no longer stops the program ("a value was freed or reset while
  one of its methods is running"), as it never did for an object that
  owns no `Box`, which is copied for the call.
- A `heap` or an arena binding of such a value is read through its handle
  in `note_operand` and kept in the same way.
- `T.m(x)` keeps `x` as `x.m()` does, and a temporary there is dropped
  after the call from the slot the method is given (it was never dropped:
  #2870, `kept_lent_box_type_method_temporary`).
- Where the keep is removed (`prune_iter_pins`: nothing between the keep
  and its end writes a place that is not the function's own; a read
  through a handle has no slot to compare with, so every store counts,
  `lent_place_root`), the method is given the handle or the pointer again
  and the read goes with the keep: the generated code of a call that
  changes nothing is the one of before.
- Replacing or freeing the `Box` of the object through the handle or the
  pointer while the method runs stops at the pin, as for a variable
  (`stopped_lent_box_behind_handle_replaced`,
  `stopped_lent_box_behind_pointer_replaced`); main went on. Replacing the
  handle itself does not: the object it named is kept until the method
  returns.

Evidence: `operand_kept/kept_lent_box_receiver_routes` (each kind of value
that owns a `Box`, the object, one that holds it in a field or in an
optional field, an instance of a generic object, by each way of reaching
the receiver: 34 lines, 31 of which differ built by main's compiler,
b1d09b78), `kept_lent_box_receiver_behind_handle`,
`kept_box_receiver_arena_binding`, and the generated area `boxbehind`
(`prog_fuzz_borrow_boxbehind`, seeds 1-200 under valgrind: the programs
of `boxheld` with the receiver behind a handle, a handle in a field, a
pointer or a `heap` binding).

Not covered: a method that is not marked `readonly` and does not change
its receiver is given the place, as it is for an object that owns no
`Box`; an object that owns no `Box` behind a handle or a pointer is given
to a method that takes it by value as the bytes it has when the call is
made, with nothing kept (#2864; a part with a `drop` block there is
guarded since #2580).

**A value that holds a part nothing keeps (#2420, operator decisions of
2026-12-18 and 2026-12-22).** The same parameter, a pointer, for a value
that holds in its own bytes a lock, a channel, a file, an object declared
`nocopy`, an object with a `copy` or a `drop` block or an interface value,
beside a `Box` or without one. It was lent where the caller keeps it, and
the callee read what a function value it ran left there: `read(w, func() {
w.set(2) })` returned 2 for an object with a `Mutex` and 1 for one with a
`Box`. The decision is option 2 of the issue: such a value is lent as the
bytes it had when the operand was evaluated, under the guard of #2320, and
the objects declared `nocopy` in it are recorded as #2391 records them. A
value that is itself an object declared `nocopy`, a lock, a channel or a
file (or an optional one) stays borrowed.

- Which values: `iron_lir_lent_by_guarded_copy` (`shared_change.c`), the
  walk of `iron_lir_lent_by_copy` with those parts let through. Never
  true together with it. `hold_kind` is not changed (the round of a loop,
  the stage of a list and the subject of a match ask it and keep such a
  value as before): the operand paths ask `operand_guarded_copy`
  (`operand_needs_hold_for`, `note_operand`, the receiver of a method that
  does not change it, written `h.m()` or `H.m(h)`: the second spelling was
  left lent where it lies by the first version, found by probing).
- Where: only where the bytes the value is read from are guarded for the
  operation (`operand_lent_guarded`: the place has an address the guard
  can name), or the value has no part to guard (`type_lent_unkept` is 0:
  only a `copy` block). The keep is `$lent_pin(slot, value)` with a
  result, as for #2319, and `note_lent_guard` takes the guard with the
  key of that keep. The variable of a `for` loop goes the same way (the
  bytes kept are those the variable read; the guard is on the element). A
  `heap` or arena binding has no keep and is lent where it lies. Where
  the keep of a part of a `for` variable yields nothing, the place it
  stands for is the variable (#2388): `ssa_mark_kept_for_variable` keeps
  the slot of the variable in memory when the value of a yielding keep
  is read out of it, as a part given by its address does. Without it
  `slot_len(x.slot)` read the element as it was by then
  (`borrow_accept/for_round_nocopy_parts`, the `slot` kind of
  `for_round/matrix.py`).
- The list of an element: a value that holds an object declared `nocopy`
  and is read out of an element of a growable list has its record in the
  buffer of that list. `note_operand` pins the lists the place is read
  out of (`hold_subject_lists`) with the pin under which a list may grow
  and its other elements may come and go (`pin_grows`, #2310; the record
  follows the element). Clearing, replacing or freeing the list stops
  the program (`list changed while one of its elements is lent by
  value`), as it did when the element was lent where it lies. Without
  the pin `hs.clear()` and `hs = []` under `use(hs[1], f)` ran, and the
  callee read an object the caller no longer had (found by probing).
  A list that is not a place to read again cannot be pinned by its name
  (`rs[next()].hs[1]`: the element of `rs` at an index that runs code).
  Such a value is not lent as a copy (`place_lists_pinned_by_name` in
  `operand_guarded_copy`): it is lent where it lies, as before, and the
  emitter pins the buffer it lies in by its address.
- The guard may be taken out by the emitter (`settle_lent_guards`: a place
  in a list that may be kept in columns has no address). The keep then
  yields nothing (`emit_settle_lent_holds` asks `settle_key_guarded`) and
  the operation is given the place, as before; what the value owns stays
  kept, which is new for such an operand and stops a program that frees a
  buffer of it under the call.
- Pruning (`prune_iter_pins`): the keep goes by the table of writes, as
  for #2319. So does its guard while the keep stays, since the guard
  carries the record against a change of a `nocopy` object, which frees
  nothing.
- The record: where the keep yields (`emit_hold_takes` on the key of the
  guard), the `$lent_guard` writes `iron_lent_copy_guard` for every object
  declared `nocopy` in the place (`emit_copy_guard_value`, the walk of
  #2431). A method that changes such an object stops at its head
  (`IRON_LENT_CHANGE_CHECK`, #2391). An object in a variable can also be
  changed without entering one of its methods, which an implementor behind
  an interface value could not be, so the same question is asked:
  - before a store to a field (`SET_FIELD`) or to an element of an array
    of fixed size or of a bounded vector (`SET_INDEX`) that lies in the
    bytes of an object declared `nocopy` (`emit_nocopy_change_check` in
    `emit_c.c`: the walk goes up the read of the place through fields and
    such elements, and ends at a list, a table, a handle or a `Box`, whose
    contents are shared with the copy). Not for a store through the
    receiver of the method itself (its head has asked) or of an init or a
    `drop` block;
  - where a place in such an object is handed by address to code that may
    write it: a `var` argument (`lower_var_argument`), the receiver of a
    method that changes it, `push`, `pop`, `insert`, `remove`, `clear`
    and `take` of a list in it, whose length lies in the object, `set`,
    `sort` and `reverse` of an array of fixed size or of a bounded vector
    in it, whose elements do, and the intrinsics `spare` and `commit` of
    a list in it. The lowering writes `$lent_changed(place)`
    (`note_nocopy_change`) where a step above the place has such a type;
    the emitter finds the object and writes nothing where there is none;
  - where a handle that writes unasked is taken into such an object:
    `Ptr.of(place)` and `view_mut()` of an array of fixed size or of a
    bounded vector in it. Taking it is the change (a pointer to the
    object itself is not: a store through it is a `SET_FIELD` and asks);
  - for a `StringBuilder` that lies in a value (a field, an element): its
    methods are intrinsics with no head, and they move its buffer, so a
    copy of its bytes read freed memory after a push (found by probing).
    The intrinsics that change it, a `var` argument and `Ptr.of` write
    `$lent_changed_self(place)`: the place itself is the object. A
    builder in a variable of its own is borrowed and is not asked;
  - after an assignment that replaces a value which holds such an object
    as a whole (`h.c = Conn()`, `h = Holder()`, an optional set to
    `null`): no store lies in the object, the object lies in the store.
    Asked when the store is done and the old value is released, so that
    a part with a `drop` block stops with the panic of #2390 as it did,
    and only for a target that runs no code (it is named a second time:
    `hs[next()].c = Conn()` has its index kept: `asked_indexes` in
    `hir_to_lir.c` notes the value each index that runs code was lowered
    to by the store, and the second reading of the target is given those
    values, so no index runs twice. An index the store did not lower as
    one value, and a target read out of a call, are not asked).
    Not asked for a store an init makes into its own object: no call
    has been given that value yet, and where it is built over a place
    that held one, the assignment that put it there asks.
    An element reached through a writable view is asked like an element
    of an array (`v[1] = H(5)`, `v[1].c = Conn(5)`).
    The read made for the question is never written as a value
    (`asked_only` in `iron_lir_compute_inline_eligible`): the question
    writes the address from the operands of the read.
  - for the methods of an array of fixed size or of a bounded vector whose
    elements are or hold such an object, which store with no instruction
    the emitter sees. `set` and `set_unchecked` are lowered as the
    assignment `xs[i] = v`, as for a list (the element they replace is
    dropped, which it was not: #2373 for these element types), with the
    index lowered first, so that it is evaluated before the value as
    `set` of an array always did, and the indexes of the receiver that
    run code before it (`ws[one()].xs.set(two(), v)`: `one`, `two`, then
    the value; `place_indexes_lowered`). A receiver that is read out of
    a call keeps the method; `set_unchecked` is checked there, as
    it is for a list of values that own something (#2796). `clear`
    asks `$lent_changed_whole` for the bytes of the array. `reverse`,
    `sort`, `pop`, `remove`, `insert` and `take` ask
    `$lent_changed_order`: `IRON_LENT_REARRANGE_CHECK` is true where the
    array lies in the bytes of a value a call reads a copy of, recorded as
    a whole beside its objects (`iron_lent_copy_guard_place`; such an
    entry answers no other question). An array that only holds the lent
    value in one element is not asked for more: the element moves as a
    whole and its records follow it, and one that is removed stops as the
    element of a list does.
    `note_nocopy_replace` writes `$lent_changed_whole(place)` for a
    target whose type holds one in its bytes (`type_holds_declared_nocopy`),
    and the emitter asks `IRON_LENT_REPLACE_CHECK` for the bytes of the
    target: `iron_lent_copy_replaced` is true where a record made for an
    object declared `nocopy` (`iron_lent_copy_guard_object`) lies in
    them. The record of an interface value (`iron_lent_copy_guard`) does
    not answer: a replaced interface value is parked or stopped by its
    own hold. Not asked for an element of a list that may be kept in
    columns.
  The three names are one glue for the passes (`strncmp` on
  `$lent_changed`): it takes, releases and writes nothing, and its
  operand is marked as an address. It is no use of the read it names
  (`instr_is_place_question` in `lir_optimize.c`: left out of the use
  counts, of the use sites and of the instructions a folded read may not
  cross), so the read the program makes is written as without the
  question. Counted, the read became a statement of its own, which for
  an element of a captured array of fixed size does not compile (#1768).
  The check is one relaxed load where nothing is recorded. It is written
  in every program that stores into an object declared `nocopy` from
  outside its methods, whether or not the program lends one: a library
  built on its own may be called under such a call.
- Not stopped: a write to a field of the object through a writable view
  or a pointer taken into it before the call (nothing names the object at
  the store); a lock or a channel in the value replaced by another (the
  callee goes on with the one it was given, which the caller no longer
  holds); the contents of a list, a map or a set the value owns (shared
  with the copy, #2876); an element of a list kept in columns (lent where
  it lies, as before, #2580); an interface value in the lent value that
  is replaced as a whole (`h.sh = Sq(8)`): the callee goes on with the
  implementor it was given, also one that is an object declared `nocopy`,
  as it does for a lent interface value (#2431, #2577).
- A stop that is not needed: a method that may change its receiver, of an
  object whose only field is the object declared `nocopy` (or a chain of
  such objects), stops at its head although it changes nothing, since the
  bytes of its receiver are the recorded bytes (the check of #2569).
- What a program pays: a value of this kind replaced under the call, or a
  list or a `Box` of it freed there, stops at the pin of #2027 where the
  callee read the new value before (the same price #2319 paid); the stops
  of the record above.

Fixtures: `operand_kept/kept_lent_box_beside_nocopy` (the kinds),
`kept_lent_guarded_copy_ways` (the ways, and what goes on running),
`changed_lent_nocopy_part_*` (19), `released_lent_copy_lock_replaced`,
the `guarded_copy_*` kinds of `lent_parts/matrix.py`, and
`lent_parts/nocopy_change_matrix.py` (the ways of changing, replacing,
moving or releasing the object by the place the value is lent from; the
cells that must go on running beside the ones that stop, and the
receiver in both spellings). Two matrices of other features meet the
record and know its stop: `stage_keep/matrix.py` (the element a stage
hands to its function holds an object declared `nocopy` and the function
changes it where the list keeps it: 24 cells of the whole matrix) and
`for_round/array_pins_matrix.py` (an array of such objects given by
value while a function changes, replaces or removes one: 22 cells).

**An interface value (#2023).** It is lent as the bytes of the place, like
an object, and may not be copied implicitly, so before #2023 nothing kept
it: `go(sh, f)` with `f` a closure that assigns `sh` freed what `go` was
reading. The place is now held for the operation with the runtime of
#1994 (`iron_match_hold`): the key is a slot of the operand's type
(`__held_at`), which tells `emit_c.c` what to drop when the hold ends, and
for an optional that the value is the first member (`&(place).value` is
the address `Iron_Optional_<Iface>_drop` hands to `Iron_<Iface>_drop`).

- When: the conditions of every other kind (`operand_needs_hold`): a
  later operand that runs code, a function value among the operands, a
  callee that is one, an operand given by address that may overlap, and a
  callee that is code of the program (#2050, above); never for a private
  place unless a later operand names it.
- Which places (`operand_place_has_address`): a binding, a field of one
  through any number of fields, handles and pointers, an element of a
  fixed array or of a list of whole elements, and an optional binding
  narrowed by a null check (the binding is read again, which runs nothing,
  to name the place). An element of a list of interface values has no
  such address (the list keeps a column for each type and releases the
  element in its column, not through `Iron_<Iface>_drop`) and is held in
  another way, below. Not what a getter lends from any other list.
- A place inside an element of a growable list (`xs[i].s`) moves with the
  buffer, and the hold goes by the address. The lists the place is read
  out of are pinned for the operation (`$hold_pin` with `pin_grows`, found
  by `match_subject_lists` as for the arm of a match on such an element),
  by the pin of an element lent by value (#2310, below): the list grows
  past its capacity and other elements are inserted and removed, and the
  hold follows the value (`kept_interface_in_element_list_changes`);
  clearing the list, removing the element the value is in, replacing or
  freeing the list stops the program (`stopped_interface_in_element_*`).
  Replacing the field or the whole element where it is goes on
  (`kept_interface_in_element`). Before the pin, a function value that
  grew the list and then assigned the field released the value at the new
  address, which nothing held. As for a match, a list that cannot be read
  again without running code (an element at a computed index of another
  list) is not pinned.
- The receiver of a method that is given the value (`readonly`) is an
  operand like the arguments; a method that changes its receiver is given
  the address, and what the address goes through is kept while the later
  operands run ("An operand given by address", #2008).
- Pruned by `prune_match_holds` like the hold of an arm: a call whose
  summary frees nothing between the hold and its end takes both away
  (`quiet_interface_proved` in `operand_kept_cost.iron`). An interface
  whose values release nothing has no hold at all (`iface_needs_glue`).
- Cost: that of an arm's hold (two short critical sections of the pin
  lock), paid only at the calls above. `Iron_<Iface>_drop` reads one
  counter more (`iron_match_park`).

**An element of a list of interface values (#2033).** A growable list of
interface values (`Iron_SplitList_<I>`) keeps a column for each
implementor and an order of entries, one for each element, that say
which column the element is in and where. `xs[i]` puts an interface value
together out of the column: the bytes of a small implementor, a pointer
into the column for a large one (`indirect_variants`). An assignment of
the element (`Iron_SplitList_<I>_set`) releases the old value in its
column, and when the new value has another implementor the last element
of the old column moves into the slot. So there is no address a hold
could go by, and before #2033 nothing kept such an element: `go(xs[0], f)`
with `f` assigning `xs[0]` freed what `go` was reading, and with a large
implementor `go` went on reading whatever element came to lie in the
slot.

The element is held by its entry in the order (`&list._order[i]`), the
place the view of a `for` variable is held by since #2192:

    Iron_Shape _v13 = <xs[0], put together>;
    _v15 = _v13;                                   /* the key: what the call is given */
    if (_v15.tag == <large>) { _hb15_<tag> = *_v15.data.<T>; _v15.data.<T> = &_hb15_<tag>; }
    Iron_Shape_lent_pin_elem(&_v15);               /* what the element owns, #2032 */
    _hg15 = _v11._tracked; _hp15 = NULL; iron_list_grow_pin(_hg15);
    iron_match_hold(&_v11._order[0], &_v15);
    Iron_go(_v15, f);
    Iron_Shape_lent_unpin_elem(&_v15);
    { void *_mp = iron_match_unhold(&_v15); if (_mp) { Iron_Shape_drop(_mp); ... } }
    iron_list_iter_unpin(_hp15); iron_list_grow_unpin(_hg15);

- Lowering (`note_operand`, `operand_split_element`): the operand is
  `xs[i]`, `xs.get(i)` or `xs.get_unchecked(i)` (the same read under
  another name), or the
  variable of a `for` loop over such a list, whose element is
  `__for_list[__for_at]` (`operand_keep_place`) or, when nothing but the
  loop writes the variable, the read itself (`value_reads_split_element`).
  The value is stored in the key, the hold is `$match_hold(read, key,
  given)`, whose third operand marks it as a hold of this kind, and the
  operation is given the key's bytes. The conditions are those of every
  other keep (`operand_needs_hold_for`); `prune_match_holds` removes the
  hold where the callee changes nothing, with the read that only named
  the element for it, and what is left is a copy of the bytes. The
  receiver of a method is an operand like any other: `s.level()` on the
  variable of a loop over a list the method can reach is held
  (`kept_interface_list_element_method`).
- The key holds a copy of a large implementor that the caller keeps
  (`_hb<key>_<tag>`, declared with the key). The pointer into the column
  would read the element that moved into the slot. The copy is of bytes
  only: nothing is retained and no `copy` block runs, and what it owns is
  kept like the parts of a small implementor (`<I>_lent_pin_elem`, which
  walks behind the cell where `<I>_lent_pin` pins the cell). The variable
  of a loop is not touched: after the call it names the element where
  the list keeps it, as before (#2136).
- The hold pins the list itself, by the registry of its buffers as the
  element was read (`_tracked`), with the pin of an element lent by value
  (#2310, below). The operation reads the key, so the list grows past its
  capacity under it, and `insert`, and `pop` and `remove` of other
  elements, go on: the hold is on the entry and goes where the entry goes
  (`_iron_sl_realloc_tracked` through `iron_list_grow_bytes`, and
  `IRON_MATCH_SHIFTED` in `insert` and `remove`). `pop` and `remove` of
  the element that is held, `clear`, and replacing or freeing the list
  stop the program. The lists around it need no pin: the order and the
  registry do not move with the list header, and the free of the list
  finds the pin. The list need not be a place that can be read again
  (`rows[pick()].items[0]`). The read that names the element of a `for`
  variable is not emitted (`emit_note_held_elements`); the load of the
  list it reads is, since the hold names the list by it. Under the
  variable of a loop the loop's own pin still stops every change that
  moves an entry.
- The variable of a loop over an `[I, unordered]` list that is read one
  implementor after another (`in_split_loop`) is held by the pin of a
  loop alone (`_hp`, `iron_list_iter_pin`), under which nothing moves:
  the list may have no order, and the loop does not know the entry of the
  element it reads. Such a list has no element to assign under its own
  name (E0329); under a `[I]` name it has, which is #2286.
- `Iron_SplitList_<I>_set` looks for a hold on the entry and hands the
  old element over as an interface value that owns it
  (`iron_match_park_value_slow`, the text #2192 added for a viewed
  element); the end of the hold drops it. The text is generated for an
  interface with a held element (`iface_elem_held`, `note_held_element`
  in `emit_split.c`).
- `reverse()` swaps entries, and the holds go with them
  (`IRON_MATCH_REVERSED` over the order, #2020, below). In a program that
  lends an element of such a list by address, `reverse()` and every `push`
  of a list pinned for a pointer or a loop stop at the pin, as before
  (`emit_c.c`, "Any push and a reverse too"); the pin of an element lent
  by value stops none of them there.

**The pin of an element lent by value (#2310).** The hold of an element of
a list of interface values, and of an interface value in an element of an
ordinary list, used to pin the list outright, so a callee that appended to
the list it was lent an element of stopped when the push passed the
capacity. Nothing reads the list under such a hold: the operation is
given the key (a copy of the bytes, and of the cell of a large variant),
and what the value owns is kept from the key. What the pin has to prevent
is a hold left on an address its value has left, since the next release
at that address would be parked and later dropped as the held type. So
the pin (`iron_list_grow_pin`, `iron_heap_track.c`) stops everything the
pin of a list stops except the operations that take the holds along:

| operation | under the pin of an element lent by value |
|---|---|
| a push past the capacity, `reserve` | the buffer moves; the pin and the holds in it follow (`iron_list_grow_bytes`, `iron_list_grow_storage`: every list grows through one of the two). While anything is held the growth takes a new block, moves pin and holds, and frees the old block last (`iron_list_grow_slow`), not `realloc`: between the free inside `realloc` and the move of the holds another thread could be given the old address, take a hold there, and see it moved into this list |
| `insert(i, v)` | the elements behind `i` shift with their holds (`IRON_MATCH_SHIFTED`) |
| `remove(i)`, `pop()` of another element | the same |
| `remove(i)`, `pop()` of the element that is held, or that the held place lies in | stops: `remove() of an element that is in use`, `pop()` for `pop` (`IRON_LIST_HANDOUT_CHECK`, the stop of a bounded vector, #2045) |
| `reverse()` | the holds go with the values (#2020) |
| `clear()`, a new list in the place, the free of the list, anything else that frees or moves the buffer (`iron_mem_free`, `iron_mem_realloc`) | stops: `list changed while one of its elements is lent by value` |
| any of these on a list kept in columns (`soa`) | stops as under any pin: each member has its own address there |

A pin of another kind on the same buffer (a `for` loop, a pointer to an
element, a list operand) stops what it stopped before; the operations
above ask `iron_list_is_pinned_hard` first. The pin is taken by buffer
address and follows the buffer (`iron_list_grow_begin` / `_end`); the code
that took it lets it go by the address it pinned, which its list value
still reads (a list value is a variable of the generated C, never an
expression written out again), and the newest entry of the thread with
that address is the one: two lists pinned for one operation have two
addresses, a pin taken under the operation has ended, and one of an
operation further out is older. The address the buffer has now is not
used: a list that grew may lie where another was pinned
(`tests/unit/test_runtime_grow_pin.c`). In
the LIR it is the `$hold_pin` of #2023 with `call.pin_grows` set, and its
`$hold_unpin` carries the flag as well: a pin is let go as the kind it
was taken as, so every path that ends such a pin later than the operation
takes the kind along (the subject of a type match that is lent its value,
`DROP_ENTRY_HOLD_UNPIN_GROWS`; the variable of a `for` loop kept for the
round, `ROUND_GLUE_UNPIN_GROWS`). An unpin of the other kind would leave
the pin in place, and a `clear()` after the operation would stop. The
arm of such a type match may change the list as a callee may
(`type_match_lent/split_list_changes.iron`, `elem_list_changes.iron`,
`stops_element_removed.iron`, `stops_list_cleared.iron`). The growth of any list also moves the holds that lie in its
buffer when it has no pin at all (the order of a list of interface values
is pinned by its registry), which before left them on the old address.

Fixtures: `operand_kept/kept_interface_list_element_queue` (the program of
the issue and a queue drained by index while handlers append),
`kept_interface_list_element_list_changes`,
`kept_interface_in_element_list_changes`, the stops
`stopped_interface_list_element_{cleared,list_replaced,popped,removed}` and
`stopped_interface_in_element_{cleared,list_replaced,removed}`; generated:
the area `ifaceelem` (`grow`, `insert`, `growset`, `insertset`,
`removeother`, `popother`).
- What a change of the element where it is would free (a method of the
  interface called on `xs[i]` by a function value) is kept as for any
  held place (#2032): a `String` is retained, a list is pinned. For a
  large implementor this is new: the callee used to read the element
  through the pointer into the column, so it saw the change, and a list
  the element owns could grow under it. It now reads the value it was
  given, like a small one, and such a growth stops at the pin
  (`stopped_interface_list_element_large_part_grows`).

Evidence: `operand_kept/kept_interface_list_element` (41 invalid reads
built by main, none with the hold), `kept_interface_list_element_in_place`,
eight `stopped_interface_list_element_*` programs, the rejected fixture
`operand_interface_list_element` (the program of the issue), and the
`kept_interface_list_element_method` (6 invalid reads and a wrong line
built by main), and the generated area `ifaceelem`
(`prog_fuzz_borrow_ifaceelem`, seeds 1-300 under valgrind: main's
compiler fails 150 of them).

Not covered:

- the variable of a loop over an `[I, unordered]` list whose elements are
  assigned through a `[I]` name while the loop runs (#2286): the loop
  itself reads freed elements there;
- an element of a list of interface values that a built-in walks
  (`xs.map`, `xs.forEach`, `xs.filter` with a function value that assigns
  an element): the built-in reads the columns itself;

Covered since #2546 (it was on this list): a library that assigns an
element of a list of interface values while the program holds it, and the
reverse. See "Across a library boundary" below.

Covered since #2050 (both were on this list): the function value that
replaces the place reaches the callee inside an object or a list given
beside it, or through a global (`operand_interface_function_in_object`,
`operand_carried_*`, `kept_interface_carried`), and a place the callee
changes by itself, by name (`operand_callee_interface_value`). The
generated test's `carried` area (`prog_fuzz_borrow_carried`, seeds 1-150
under valgrind) draws the kinds, the carriers and the places: 95 of the
150 programs read freed memory built by the compiler before the change,
none after.

**What a lent interface value owns (#2032, operator decision of
2026-12-15).** The hold of the place answers a value that is *replaced*
there. A value that is *changed where it is* releases a part of itself,
not the value: a method of the interface that changes its receiver, called
on the place by a function value the callee runs, assigns a `String`
field, grows a list, replaces the payload of an enum. Nothing is released
at the place, nothing is parked, and the callee's bytes go on naming the
part that was freed. So the hold also keeps every part the value owns,
for as long as the place is held:

- When the hold starts, the bytes of the place are copied into the key of
  the hold (`__held_at`, a slot of the operand's type that existed only
  for its address), and `Iron_<Iface>_lent_pin(&key)` walks the copy by
  its tag. When the hold ends, `Iron_<Iface>_lent_unpin(&key)` walks the
  same copy before the parked value, if there is one, is dropped. The
  walk is over the copy, not the place, so the same pointers are let go
  that were kept, whatever the place holds by then.
- A `String`, a `shared` or `weak` handle, a function value: retained and
  released. The assignment that replaces one releases a count the hold
  still has, and the callee reads the value it was lent.
- A list, a map, a set, the cell of a `Box`: pinned
  (`iron_list_iter_pin`, the pin of a lent list, #1522). A push past the
  capacity, a `remove`, a `clear`, a replacement of the collection or of
  what holds it stops the program with the pin's panic. A change that
  leaves the buffer where it is (an element is written, a push within
  the capacity) goes on. A list of interface values is pinned on its
  registry (`_tracked`), a map and a set on their state array (`st`),
  a box on its cell (`Iron_Box_<T>_free` looks at the pins).
- The cell of a boxed payload of a recursive enum: pinned
  (`iron_mem_free` looks at the pins), and what lies behind the cell is
  not walked. A payload cannot be changed where it is, only replaced with
  the enum.
- The cell of a variant kept behind a pointer (a variant that is large
  beside the others, `indirect_variants`): copied, see "The callee reads
  the value as it was at the call" below.
- The walk goes through an object, a tuple, an optional, a fixed array
  and a bounded vector, an enum (by its tag) and an interface value held
  in a field (its own `_lent_pin`): the parts the drop glue releases,
  kind for kind (`emit_lent_stmt` in `emit_helpers.c` beside
  `emit_elem_lifecycle_stmt`). Not walked: a `Mutex`, an `RWLock`, a
  `Channel` and a `FileHandle`.
- It is emitted with the hold (`emit_c.c`, `$match_hold` with a key of
  interface type), so `prune_match_holds` removes both together and a
  call that is proved quiet pays nothing (`quiet_interface_proved`).
- A value released at another address than the held one, because the
  element it lies in was moved inside its buffer, is not parked. Nothing
  moves a held value in that way now: `reverse()` moves the hold with
  the value (#2020, see "Elements that change places where they are"
  below; `operand_interface_element_reversed` runs to its end), and
  `remove` and `insert` on a bounded vector shift the elements behind
  the index with one `iron_mem_move`, and tell the holds
  (`IRON_MATCH_SHIFTED`, #2045, see "Elements that move inside a bounded
  vector" below): the value is parked where its element went, and
  `operand_interface_bounded_shift` runs with the checker off.

**The callee reads the value as it was at the call, whatever the size of
the variant (#2088, operator decision of 2026-12-16).** A variant that is
large beside the others is kept behind a pointer, so the bytes of the place
hold the pointer. Lent those bytes, the callee read the value where the
caller keeps it, and a method of the interface that changes its receiver,
called on the place by a function value the callee runs, was seen by the
callee for a large variant and not for a small one (`small: 1`,
`large: 2`). Where the place is held, the callee is now given the key of
the hold instead of the place:

- `$match_hold(place, key, value)` for an interface operand has a result:
  the value the operation is given (`note_operand` in `hir_to_lir.c`
  returns it). `value` is the read of the place the operation was given
  before. No instruction is added, so no value of the function is
  renumbered.
- Where the hold is removed (`prune_match_holds`), and where no variant of
  the interface is kept behind a pointer, in the interface itself or in an
  interface value it holds by value (`emit_iface_lent_takes`, settled by
  `emit_settle_lent_holds` once the layout of the interfaces is known),
  the uses of the result are given `value` again and the hold yields
  nothing (`iron_lir_hold_yield_place`). The C of such a call is what it
  was: the corpus comparison shows no difference outside the programs
  that lend a large variant at a held call.
- Otherwise the hold is emitted with `Iron_<Iface>_lent_take(&key)` in the
  place of `_lent_pin`: for a variant behind a pointer it allocates a cell,
  copies the variant into it (an assignment of the struct: nothing of the
  value runs), points the key at the copy and keeps what the copy owns as
  the parts of a small variant are kept (counted parts retained, buffers
  pinned). An interface value held in a field is taken the same way, in
  the key or in the copy. Then `T result = key` (`key.value` for a
  narrowed optional) is what the operation reads. `_lent_untake` lets the
  parts go and frees the copy when the hold ends.
- A value that holds an interface value and is kept by what it owns
  (`$lent_pin` on the slot of its bytes, #2027: an object with an
  interface field, a fixed array of interface values) had the same
  difference, one level down. Its keep yields the value in the same way:
  `$lent_pin(slot, value)` with a result, `emit_lent_value` with `take`
  walks the slot and takes each interface value in it, and the operation
  is given the slot. `emit_lent_value_takes` says whether the type
  reaches a variant behind a pointer; where it does not, and where
  `prune_iter_pins` removes the keep, the operation is given `value`.
- The caller's cell is no longer pinned. A value replaced at the held
  place is parked as before, and one replaced elsewhere (an interface
  value in a field, assigned by a method) is freed where it is replaced:
  the callee reads its copy.
- So a list owned by a large variant is pinned from the copy, and growing
  it under the call stops the program as it does for a small variant
  (`stopped_interface_large_variant_list_grows`).
- The hold of an element of a list of interface values (#2033) is
  `$match_hold(element, key, value)` too, without a result: three operands
  and no result is that hold, three and a result this one
  (`iron_lir_hold_yields`), and a hold that goes back to the place loses
  its third operand. That hold gives the operation the key already, with a
  copy of a large implementor the function keeps, so the element itself
  needs nothing more. Its glue (`_lent_pin_elem`) takes an interface value
  the element holds, in the key or in that copy, as `_lent_take` does:
  the callee read the inner value where the list keeps it otherwise
  (`kept_interface_list_element_nested`).
- An interface whose values can hold, by value, a part that the keep
  neither retains nor pins and whose release runs code or gives a resource
  back is not taken (`lent_type_unkept`: a lock, a channel, a file, an
  object declared `nocopy` other than a `Box`, whose cell is pinned, and
  an object with a `drop` block, in an implementor or in a value it holds
  by value). `emit_iface_lent_takes` is false for it and the callee is
  lent the cell where the caller keeps it, as before #2088. The copy
  would be a second set of bytes of such a part, and the callee would read
  it after the `drop` of the caller's had run
  (`kept_interface_large_variant_nocopy`). A small variant is lent that
  way already, by its bytes: that is #2320, and the difference between
  the sizes stays for such an interface until it is closed.
- Cost, measured with callgrind on a release build (`--release`), one
  call of `read(l, f)` with a large variant of nine `Int` fields: see the
  pull request of #2088. It falls only on calls that are held and whose
  interface has such a variant.

Fixtures: `operand_kept/kept_interface_variant_size` (the program of the
issue with a small and a large interface value in a field, an argument
given twice, an optional, a narrowed optional, a field, an element, a
`for` variable, a copy the callee returns and an object that holds the
interface value: 16 of its 26 lines differ when it is built by main's
compiler, 81089864),
`kept_interface_changed_in_cell` (its output is now that of
`kept_interface_changed_in_place`), `kept_interface_large_variant_cell`
(was `stopped_`: the field is replaced and the callee reads its copy) and
`stopped_interface_large_variant_list_grows`.

Fixtures: `operand_kept/kept_interface_changed_in_place` (every counted
kind, changed twice, then replaced, and an optional; main's compiler,
8c933b7f, builds it into 69 invalid reads),
`operand_kept/stopped_interface_*` (13 programs at the time, one for each
kind of buffer and each way to hold one; 11 of the 12 that read the part
after the change read freed memory built by main's compiler),
`compile_fail/borrow/operand_interface_changed_in_place` and
`operand_interface_part_replaced_in_place`, and the generated test's
`ifaceowned` area (`prog_fuzz_borrow_ifaceowned`, seeds 1-200 under
valgrind: 100 of the 200 programs read freed memory built by main's
compiler, none with the pins).

Evidence at the time of the change: `operand_kept/kept_interface_values`,
`kept_interface_nested` and `kept_interface_in_element` (main's compiler,
af3f2b3e, builds them into 33, 14 and 11 invalid reads) run under valgrind
with leak checking in the default and the release build by
`borrow_operands_memcheck.sh`; the generated test's `ifaceheld` area
(`prog_fuzz_borrow_ifaceheld`, seeds 1-150 under valgrind: 118 of the 150
programs read freed memory built by main's compiler, none with the hold).

The parts:

| Part | Where | What it keeps |
|---|---|---|
| What a function changes | `Iron_OperandWrite` in the effect slot of `borrow_structural.c` (`EffectSlot.writes`), filled by `iron_borrow_operand_write_visit` in the same walk and closed over calls in the same fixpoint | a list of at most 64 places (a parameter, `self`, a named global, what a handle of a given type refers to, with up to 8 steps and the type at each step); more than that, or a path too deep, becomes "everything" |
| A function without a body | `iron_borrow_operand_write_summary` | what its declared summary says it writes; for an interface method, the union over the methods that implement it; for a declaration of a library stub, the list its `//iron:changes` line states (`stub_changes`), and "everything" without one |
| What a library stub states | `iron_borrow_operand_changes_text`, written by `borrow_stub.c` above each function, method, `init`, block and interface method (format 7; the `lends` items format 8) | the list as the library's build inferred it, item for item, with the type at each step spelled as in source, and the two markers `calls(I.m)` and `blocks` for what only the consumer's program knows |
| The cache | `iron_borrow_structural_effects_hash` mixes `iron_borrow_operand_writes_hash` | a callee whose list of changes differs gives its callers another key |
| The rule | `iron_borrow_rule_operands` | holds of the earlier operands (by value or by address), changes of each later operand mapped through its arguments, then the operation's own callee against what it holds by value |

Decisions taken in the rule, each with a fixture:

- An element replaced where it is (`xs[0] = v`) does not end a list held
  whole: the header read before is still the list
  (`operand_near_misses.iron`). It does end a held `xs[0]`
  (`operand_element_assigned`).
- A change behind a handle the held value holds is not a change of the
  held value.
- Different roots are compared only when one of them is indirect (`self`,
  a `var` parameter, behind a pointer or a handle) and then by the type at
  each step: two globals are never one place, a `var s: String` parameter
  and `self.nm` may be (`operand_alias_parameter`).
- A lambda written as an argument is not run while the operands are
  evaluated; it is checked with the callee: when the callee's summary says
  it calls the parameter, the lambda's changes are compared with what the
  call lends by value (`operand_callee_callback`).
- The callee's own changes are compared with what it was lent, except a
  change it makes through the same argument and a `shared` receiver, which
  the method call retains (#544). A function value the callee runs is an
  unknown change (`IRON_OPW_UNKNOWN`); when it is one of the callee's
  parameters the write carries the parameter's index, so that the caller
  reads the argument instead: a lambda or a named function is compared by
  its own changes, and only where the callee's summary says it uses the
  lent parameter after the call (`calls`, `then_uses`); anything else
  stays unknown and conflicts with a lent global and a lent local that a
  closure or a pointer shares (`operand_callee_named_function`,
  `operand_callee_function_value`, `operand_callee_callback_field`). It
  does not conflict with a lent place behind `self`, a `var` parameter, a
  pointer or a handle: see "Not followed".
- A call through an interface is the union of the methods that implement
  the signature in the program, the copies of a default body included
  (`iron_borrow_operand_implementations`, `operand_interface_default`,
  `operand_interface_method`). This is the one part of the rule that reads
  the whole program: see the decision recorded on #1522.
- A site that already has an E0377, E0328 or E0330 gets no second report.

Found by probing the rule with programs written against it (30 accepted
programs that read freed memory, each now a fixture or a generated shape):

- No bound on the number of operands (`operand_many_arguments`,
  `operand_many_parts`): the arrays of a call are allocated past 8.
- `drop` and `copy` blocks (`operand_drop_block`, `operand_copy_block`,
  `operand_drop_in_callee`): an expression whose type holds an object with
  such a block runs it, so the block's changes of globals and of what
  handles refer to are changes of the expression, and of the function it
  is in (`blocks_of`, an edge and a write for each).
- A `drop` or `copy` block of a type read from a library stub (#1611) is
  declared there without a body. Its write list is the one the stub states
  above it (#1635, next item); in a stub older than format 7 it is
  `IRON_OPW_ALL`, more than any block does. Such a declaration is no unit
  of the result (`iron_borrow_decl_is_library_block`): the stamps above its
  object speak for it in the reach pass, and `//iron:caps blocks` in the
  effects pass. `tests/integration/stub_blocks.sh` has the program that
  main accepted.
- A function of a library stub (#1635). The write list of a function
  without a body was read from its summary, which has no item for a write
  through a handle or a pointer, for a function value kept in a field and
  run, or for the blocks of the values the function ends: `wipe(c)`, which
  assigns `c.s` through a `shared` handle, had the empty list in a consumer
  of the stub, and `width(c.s, wipe(c))` was accepted there and `E0377`
  with the library's source. The library's build now writes the list it
  inferred above every declaration of the stub (`//iron:changes`, format 7,
  syntax in `borrow_operands.c` above `type_in_stub`), and
  `stub_changes` reads it back into the same `Iron_OperandWrite` items, so
  the consumer's rule sees what the source build's sees. The parts:
  - *Types.* An item carries the type at each step, which the comparison of
    two references needs (`change_hits`). The line spells them
    (`iron_type_to_string`); the reader does not parse types. The stub ends
    with `func __iron_changes_types_<package>(_0: T0, _1: T1, ...)`, whose
    parameters the consumer's front end resolves like any others, and a
    type is found by its spelling among them (`stub_types`). The function
    is no unit of the borrow result and is not lowered
    (`iron_origin_is_stub_changes_types`, which is true of the function of the blocks below as well). Only types the stub is sure to
    declare are spelled (`type_in_stub`: the language's own, and plain
    objects, enums and interfaces of the library's source; the private ones
    are declared because `stub_private_scan` reads the lines). A list with
    any other type (a generic instance, `Map`, a function type, a type of
    another package) is written `all`.
  - *What only the consumer's program has.* Two things in a write list are
    read from the whole program: the implementations behind an interface
    signature, and the blocks a value of an interface, a function type or a
    type parameter may run (`collect_blocks`). A library cannot list those
    of a program that does not exist yet, so its lists carry two markers,
    `IRON_OPW_CALLS` (the signature) and `IRON_OPW_BLOCKS`, which are
    changes of nothing by themselves (`change_hits`), follow a list through
    its callers like the other items, and are written `calls(I.m)` and
    `blocks`. Only the stub's writer asks for them
    (`iron_borrow_operand_far_markers`), around the table it builds again
    from the same summaries after the check: the lists of a check, and the
    cache keys made of them, have neither. The reader adds for them (`stub_far_changes`) what the
    implementations and blocks outside the stub change far from their
    arguments. "Outside the stub" is by body, not by file name
    (`stated_by`): an instance of a generic type of the library, and the
    copy of an interface's default method in a type of the consumer, are
    made in the consumer under the stub's name, and the library's build
    never saw them. An implementation that changes its receiver or a `var`
    parameter makes the list `IRON_OPW_ALL`: which place the library gave
    it is not stated, and a guess would accept a wrong program. That is an
    over-rejection (see the gap table). The effect table reads those
    declarations first (`iron_borrow_operand_stub_edges`).
  - *Blocks of types the stub does not declare.* A consumer that ends a
    value of an interface or a function type may run the `drop` block of a
    private type of the library, which its program has no declaration of.
    The stub therefore begins with `func __iron_changes_blocks_<package>()`
    under one line: the union of what the library's blocks change away
    from their own value (`iron_borrow_operand_blocks_text`; no line when
    that is nothing). The consumer files it among the blocks of the
    program (`read_blocks`), so "any block" has it; it is written first so
    that `stub_private_scan` declares the private types it names. A report
    names it `a block of library <package>`.
  - *Bodies of a stub are never set aside.* `ironc check` elides the
    bodies of the standard library that a program does not reach by name
    (`stdlib_reach.c`), and a stub counted as standard library there: the
    method of a generic library type that only the library calls had an
    empty body and the empty list. A stub's declarations are now roots of
    that closure like the program's own.
  - *The cache.* A block of a library is no unit and no function names it,
    so a unit's key did not cover its line: every key now has the hash of
    the lists of the library blocks and of the two `__iron_changes_`
    functions (`Keys.library_blocks`).
  - *A private global of the library* has no declaration in a consumer (a
    stub declares the `pub` globals only, #1612; an item under one of those
    names its declaration like an item under a global of the program): the
    item keeps its type and steps with no declaration (`Path.far_global`). It is compared as the variable it is,
    its own storage and no part of another value (`variable_storage`), and
    is the same place as no variable of the consumer. Two of them with the
    same type and steps are one item (`add_write`). A consumer that is
    itself a library writes it `global(_)`.
  - *No line, a line that cannot be read, a stub of an older or a newer
    format:* `IRON_OPW_ALL`. A stub older than format 7 is rejected at
    every operand in use across a call into it until the library is built
    again; accepting is what the bug was.
  `tests/integration/stub_changes.sh` checks 25 consumers against the stub
  and against the library's source, in the three modes, and, given a
  compiler from before the fix, that the programs it accepted read freed
  memory under valgrind; it pins the two over-rejections above.
  `tests/fuzz/stub_changes_fuzz.py` (`stub_changes_fuzz`) generates a
  library and a consumer of 14 functions for each seed and requires the
  same verdict for each function from the stub and from the source. The
  source build is the reference: the generator has no model of its own. At
  the time of the change seeds 1 to 3000 agreed (6,696 functions rejected,
  35,304 accepted); with the compiler before it, seeds 1 to 30 had 13
  functions accepted against the stub and rejected with the source.
- A reference to a part (`operand_part_of_var_parameter`,
  `operand_part_behind_pointer`, `operand_part_of_global`,
  `operand_part_behind_handle`, `operand_part_of_fixed_array`): under
  different roots, a held place reached through a reference conflicts with
  a replaced value whose type may hold what the reference refers to
  (`type_holds`, through fields, elements, payloads and handles), and a
  value held as it was read conflicts with a change through a reference to
  something its type holds by value. A number written frees nothing. An
  object behind a handle that is a local or a value parameter is exempt
  (`kept_by_handle`): the local retains it, and for a parameter the caller
  is held to the rule for the place it read the handle from. Without that
  exemption `obj.values.push(self.value(..))` in the JSON reader is
  rejected, since a list of JSON values may hold a handle to an object.
- The runtime's list methods (`operand_runtime_for_each`,
  `operand_runtime_map_named`, `operand_runtime_map_later`,
  `operand_for_each_element`): a bodiless method of the runtime reads its
  receiver by value and runs every function it is given.
- A callee that runs its function parameter between reading what it was
  lent and using it (`operand_callee_runs_parameter`): the summary's
  `then_uses` says the parameter is used after the function returned, not
  that it was read before, so the callee check no longer asks for it. A
  callee that is done with the parameter before it runs the function is
  rejected too (`lent_during` in the generated test).
- During the call an element replaced where it is counts when its type
  owns memory (`operand_callee_iterates_element`,
  `operand_callee_holds_element`), and a map lent by value is stale once
  the function adds an entry (`operand_map_by_value_grows`).
- A receiver given by address that is an element or lies behind a handle
  (`operand_receiver_behind_handle`). A `var` argument behind a handle
  keeps the object alive in generated code and is not held; an interface
  value replaced while its method runs stops at a run-time check and is
  not held either.

Found by a second probe (23 more accepted programs that read freed memory,
and 4 that were inside the gap as worded and are closed all the same):

- The function called is a value (`operand_function_value_called`,
  `operand_function_field_called`, `operand_function_element_called`,
  `operand_closure_called_on_capture`): a call with no declaration behind
  it is held to the callee's side of the rule. A lambda held by a `val` of
  the function is what its body does; any other value may be any function,
  which changes every global and every local a closure or a pointer
  shares. The function value itself is an operand of the call. A closure
  called through a local binding is kept by generated code for the call
  (`closure_replaces_itself.iron`) and is not held; one read from a
  global, a field or an element is not kept (#1542), so a call of a
  function kept in a mutable global is rejected whatever the function does.
- A place given to a function value: every place given to one counts as
  replaced, and a function that gives a parameter on to a function value
  has a write of that parameter in its list even when it received it by
  value (`Change.given`). The rule was written when a function with a
  `var` parameter could be a function value (#1541). That is `E0395` in
  the type checker now, in every mode, and its three fixtures are rejected
  there (`tests/compile_fail/var_param_value_operand_*.iron`): with the
  checker off they no longer build, so no program is left that shows the
  rule standing for a failure at run time. The rule itself is unchanged;
  whether it can go is part of #1540.
- A fixed array and a bounded vector (`operand_fixed_array_element`,
  `operand_bounded_vector_element`, `operand_fixed_array_of_lists`) are
  read element by element: the exemption for an element replaced where it
  is holds for growable lists only.
- `drop` and `copy` blocks behind an interface value, a function value or a
  type parameter (`operand_drop_through_interface`,
  `operand_drop_through_closure`): what such a value is, or captured, is
  not known where it is replaced, so it may run any block of the program.
- A lambda written in an argument (`operand_lambda_run_from_list`,
  `operand_lambda_in_object_argument`) is compared with what the call is
  lent whether or not the callee's summary says it runs its parameter: the
  callee may run it from a list, a field or another closure. Lambdas
  written inside a construction that is an argument are found too.
- A local of the function named directly is never a part of an object
  behind a `shared` handle (`own_storage`, `in_shared_object`): without
  this a lambda that assigns a captured local string conflicts with a lent
  `h.name`.

Found by a third probe (20 more accepted programs that read freed memory):

- A place more than eight steps down taken by address
  (`operand_deep_receiver`, `operand_deep_var_argument`): a path that is
  cut says nothing about the steps that were dropped, so it is held, and a
  change that meets its kept steps hits it.
- `free()` of a list (`operand_list_free`) has no row in the table of
  built-ins and ends the storage.
- A bare name as a later operand (`operand_copy_block_of_stored_name`) is
  looked at when its type has a `drop` or `copy` block: storing it runs
  the block.
- A built-in that ends, replaces or copies the values in its receiver
  (`clear`, `remove`, `pop`, `put`, `set`, `free`, `copy()`, a slice) runs
  their blocks while it works on the receiver
  (`operand_clear_runs_drop`, `operand_map_remove_runs_drop`,
  `operand_slice_runs_copy`): the receiver is compared with what the
  blocks of its type change (`check_blocks`). Plain assignment and reads
  (`len`, `get`) are not: the probes that replace a container by
  assignment ran clean, which is an observation, not a proof. (It was
  not one: `gds = [...]` while the `drop` block of an old element assigns
  `gds` read freed memory, #2009. The generated code stops it now; the
  rule still accepts it.)
- A type nested more than 16 levels (`operand_drop_deeply_nested`) and a
  lambda more than 6 lambdas away (`operand_lambda_chain`) are not
  followed further: any block, any change (`IRON_OPW_ALL`).
- An interface value that is an element of a list
  (`operand_interface_element_receiver`): the run-time check that stops a
  method whose interface value was replaced guards a variable or a field,
  not an element of a list that is replaced.
- A handle that is the result of a call (`operand_call_result_receiver`,
  `operand_callee_call_result_receiver`,
  `operand_receiver_through_call_result`) is a place with no root: some
  object of its type. A method's change of `self` is no longer dropped
  when the receiver is not a variable.
- A closure given to a `var` parameter of function type
  (`operand_function_var_parameter`) is called where the caller keeps it:
  the argument is held like a value, and a `var` parameter that is called
  is not "kept for the call".

The same probe found two over-rejections, both fixed: a function named in
an expression is not a value that runs blocks (every call counted as
running every `drop` block of the program), and a variable named directly
is its own storage, never a field or an element of another value
(`self.name` beside a later operand that assigns a global `String`).

Found by a fourth probe (11 more):

- A `shared` map or set under a built-in that runs blocks
  (`operand_shared_map_remove_runs_drop`,
  `operand_shared_set_remove_runs_drop`): the receiver that is compared is
  what the handle refers to, also when the handle is the result of a call.
- A path cut past eight steps against a change through another root
  (`operand_deep_handle_by_value`, `operand_deep_var_argument_alias`): what
  lies past the cut may be behind a handle, so a cut path meets every
  change made through a reference or to a variable others can reach, and a
  call of a function value.
- An element of a list of interface values given to a `var` parameter
  (`operand_interface_element_var_argument`): an element given by address
  is held for the callee's own changes too; the older part of B3 does not
  follow a change of the list that is made through an interface call.

Four probes found 30, 27, 20 and 11 accepted programs that read freed
memory, each time in forms the one before had not tried. The rule is a
list of cases over every way a place can be read in place and every way
it can be changed, and nothing shows that the list is complete.

Two rejections are of programs that do not read freed memory but read a
list that is no longer the list: `total(xs, clear_it(xs))` (clear() empties
the slots and keeps the buffer, so the callee reads empty elements of a
list that still claims its old length) and `xs.len()`-style accessors
whose receiver a later argument replaces. They are rejected by the same
statement of the rule; `stale_length` in the generated test counts the
first.

Evidence at the time of the change: the generated test's `operand` area
(`prog_fuzz_borrow_operands`, seeds of its own). Every program it builds to
break the rule was checked under valgrind with the compiler before the
change, which accepted all of them.

### A match arm that views its subject (#1571)

`borrow_operands.c` ("A match arm that views its subject"), a client of
the flow engine (`borrow_flow.h`) run after the operand rule on the same
change lists. The fact is in the generated C: the binding of an arm is
`_v18 = _v10.data.Items._0`, a list header, an object or an interface
value read out of the subject without a copy or a retain, when the
payload owns a list, is or holds an interface value or a `nocopy` part, or
is a value of a recursive enum (`iron_type_pattern_views_payload` and
`iron_type_enum_has_boxed_payload` in `types.c`, which lowering and the
rule share), and the binding of a type match on a local is the local,
read through a cast. `self.state = State.Idle` in the arm frees what
`steps` refers to. It was accepted in every mode and valgrind reports the
read; a type match read the new value as the old type.

The state of the flow is four bits for each match: the subject was
replaced and nothing stops the program (`always`); it may have been
(`checked`); an arm that binds a view is running (`active`); a task that
reads a view was started (`task`). A view is the binding of such an arm,
the bindings of a `match` on a view, the variable of a `for` loop over
one, and a `val`, a `var` or an assigned local whose type can carry a
reference (a pointer, a `View`, a function value, an object with such a
field) and whose value mentions a view. Changes are the ones the operand
rule lists (`node_changes`, `callee_changes`, `change_hits`), plus `free`.

| Case | Verdict | Why |
|------|---------|-----|
| The same variable is changed (by name, by a callee that is given it, by a lambda written in the arm) and a view is read afterwards, is lent to the call that makes the change, or is read by a task that was not awaited | `E0377` on every build (`iron_borrow_violation_always`) | nothing stops the program at run time; decided on #1571 |
| The list the subject is an element of, or a place around that list, is changed while an arm that binds a view runs | pinned at run time for that arm (`$iter_pin` in `hir_to_lir.c`, the pin of `for`); `E0377` with the checker, at the change, with or without a later read | the pin does not wait for a read, and what the checker accepts must not stop at it |
| The matched element is assigned where it is, or the subject is an element of a fixed array | as the first row | no buffer moves and no pin sees it |
| The change only may reach the subject: a handle or pointer to a value of its type, a `var` parameter beside the subject, a function value | `E0377` with the checker only | the operand rule's "may" (`change_hits`); a default build accepts it and the generated code holds the subject for the arm (#1994, below) |
| The subject is a temporary: a call's result, a getter, `m.get(k)` of a map that copies | no rule | the match owns it (`iron_hir_expr_is_place`) |

`--no-borrow-check` on the command line (not the manifest's `off`) and
`//iron:noborrow` waive the every-build error: `borrow_witness.c` and the
memory test below build the rejected programs that way to show what they
do.

Which lists are pinned is decided twice and must agree: `match_subject_lists`
in `hir_to_lir.c` and `pinned_step` in `borrow_operands.c` (a growable list
that is a place to read again; `reads_only` mirrors
`match_place_reads_only`). The generated test fails when they differ: a
subject the rule takes for pinned that is not stops nothing and reads
freed memory.

The clear and free helpers of a list of lists and of a list of handles
(`emit_helpers.c`) did not check the pin. `hs.clear()` under `match
hs[0].state` with `hs: [shared Box]` let go of the object the arm was
reading; they check it now, as the helpers of every other list do.

Known limits, each with a fixture or a line in the generated test:

- The index is not compared: `xs[j] = v` under `match xs[i]` is the
  element matched. An arm that assigns another element and then reads the
  payload is rejected.
- A lambda written in the arm counts where it is written, whether or not
  it is called before the read.
- A task that reads a view keeps reading it until its handle is awaited;
  with two such tasks, or one without a handle, until the function ends.
- A callee that is given the view and changes the subject is rejected
  whether or not it reads its parameter after the change: the summary of
  a function does not order its reads and its changes.
- The "may" row is not checked in a default build: the subject is held
  at run time instead (next section).
- The subject is the variable of a `for` loop and the element is assigned
  in place: not this rule's. The assignment is rejected by the rule of
  #1538 ("An element changed under the loop that reads it").

Evidence at the time of the change: `tests/integration/borrow_match_view_memcheck.sh`
builds every `match_view_*` fixture with `--no-borrow-check` and requires
a valgrind error or the pin's panic, and runs the accepted near misses
clean; the generated test's `matchview` area (`prog_fuzz_borrow_matchview`,
seeds of its own).

### The subject of a match held in generated code (#1994)

The rule above rejects a change that only may reach the subject where the
checker runs, and nothing where it does not. By the decision on safety by
mode (2026-12-14) a default build must not read freed memory there, so the
generated code holds the subject, in every mode and whatever the checker
found.

**What is generated.** For each arm of an enum match that binds a view
(`match_arm_views_payload`), when the subject needs it
(`match_subject_needs_hold`, `hir_to_lir.c`): `$match_hold(subject,
__match_scrut)` where the arm starts and `$match_unhold(__match_scrut)`
first on the arm's scope, so it runs last on every way out (the end of the
arm, `return`, `break`, `continue`). `emit_c.c` turns them into

    iron_match_hold(&<place of the subject>, &__match_scrut);
    ...
    { void *p = iron_match_unhold(&__match_scrut);
      if (p) { <Enum>_free(p); iron_match_parked_free(p, _Alignof(<Enum>)); } }

and every generated `<Enum>_free(v)` starts with `if (iron_match_park(v,
...)) return;`.

**The runtime** (`iron_heap_track.c`, "Match subjects held for an arm"): a
table of the holds in the order they were taken, under the pin lock, with a
count read without the lock so that a release costs one load when no arm
holds anything. An entry is the address of the place and a key (the
address of the arm's copy of the subject). A release at a held address
copies the value into a parked block instead of freeing it; every armed
entry of that address shares the block and is disarmed, and the block is
released by the last of them to end. So:

- the arm keeps reading the bytes it copied at the `match`, which still
  own what they refer to;
- an arm entered after the replacement (a nested match of the same place,
  the next round of a loop, a recursion) holds the new value, and a second
  replacement parks that one for it: at most one value is parked per arm
  that runs, so a loop in an arm does not accumulate;
- two arms that read the same value (a function the arm calls matches the
  place again; another thread) share the parked block, which is why it is
  counted and not kept in the frame of one of them;
- a release that goes by a held address for another reason (the address
  was reused after its object was freed without a release there) is put
  off until that arm ends and nothing else: the releaser owned the value
  and was giving it up.

The hold goes by the address of the place, so it is exact as long as the
value is released where the match read it. Assignment of a variable or a
field, replacement or release of an object the subject lies in, and the
drop of a handle's object all release in place. The assignment of an
element copies the old element out and releases the copy after the store
(`__old_elem`): `$match_moved` there moves the holds on the element and on
places inside it to the copy (`IRON_MATCH_MOVED`). The optimizer must not
turn the place into a forwarded copy: `lir_collect_receiver_loads` keeps
the load at the root of the place of a `$match_hold` and of a
`$match_moved` (found by a subject assigned just before its match, whose
hold named a temporary). `xs.get(i)` hands the element out by value, so
the hold of such a subject is taken on `xs[i]` (`match_hold_place`), read
again where the subject was; where that cannot be written (a computed
index, what a map lends) the subject is not held.

**When no hold is taken**, each a fact of the source alone, none of the
checker's result:

1. the subject is no place (a call's result; `__match_subj`);
2. the place is private (`place_is_private`, the predicate of the operand
   keep): only a statement of the function that names the binding can
   replace it, and a read of a view after such a statement is the
   every-build `E0377`. This is the one omission that leans on the rule
   above; `--no-borrow-check` waives that error and such a program still
   reads freed memory (the `unkept` fixtures of the memory test show it);
3. the subject is a part of a view (the binding of an outer arm) reached
   through no handle or pointer: it lies in the place the view was read
   out of, which is held or private. A `for` variable is no such view:
   it is held as the element it copied (#2136, `for_element_place`, in
   "What the callee changes by itself" above), and only the variable of
   a loop that has no element to name is left alone;
4. the enum releases nothing (`enum_needs_glue`).

5. the arm can release nothing (`prune_match_holds`, `lir_optimize.c`,
   run with the pruning of loop pins and on the same fact): between the
   hold and each of its ends there is no free, release, spawn, await or
   arena pop, no glue call other than the copy and drop of a String
   binding, no assignment of an element of a list of interface values,
   and no call other than printing, the length of a list or of a String
   (by the runtime's name, never a function of the program that has such
   a name), and functions of the program whose summary shows no free and
   no spawn. A call of a function value, of an interface method or of
   any other runtime function keeps the hold, and so does a path that
   reaches a `return` or a `switch` before an end.

**Cost.** A release of an enum value: one relaxed load. An arm with a
hold: two short critical sections of the pin lock and a slot of the table,
about 125 instructions per arm entered (callgrind, `--release`, a method
matching `self.state` a million times: 38,204,890 instructions without
the hold, 163,205,875 with it). The pruning above removes it from the
arms that only compute: that loop is back at 38,204,894.
`$match_hold` and `$match_moved` free nothing in a function's summary;
`$match_unhold` is pessimistic like every glue call, since it may run the
`drop` of what was parked.

**Not covered**, each filed:

- the binding of a type match on a local that a closure shares or that is
  a `var` parameter is the local itself, not a copy of its bytes: it has
  a hold of its own kind (#2019, next section);
- what a map lends is not held, and needs no hold: `m.put(k, v)` under
  the arm stops at the table's pin;
- the variable of a `for` loop was not held when this was written; it
  is held as the element since #2136
  (`tests/integration/match_held/for_variable.iron`).

Evidence at the time of the change: `tests/integration/match_held/` (18
programs, each a shape main's compiler built into a read of freed memory)
run in the default and the release build under valgrind with leak checking
by `borrow_match_view_memcheck.sh`, which also requires that
`match_held_private.iron` takes no hold; the generated test's `matchheld`
area (`prog_fuzz_borrow_matchheld`, seeds of its own, run under valgrind:
`PF_BORROW_MEMCHECK`), whose programs check the numbers they read.

### A type match on a place whose value cannot be copied (#2397)

A type match whose subject is not a local binding evaluates the subject
once into a binding of its own (`__type_match`, `hir_lower.c`) and the
arms read that binding. The binding was lowered as any `val`: copied out
of the place and dropped when its scope ended. The copy glue of an
interface clones what a copyable implementor owns and leaves a `nocopy`
implementor as it is, so for such a value the binding was a second owner
of the bytes in the place: the `drop` block of the object ran when the
binding's scope ended and again when the place was released. A subject
read with `get` out of a list (`match xs.get(i)`) was a view of the
element with nothing to keep it, and an arm that assigned the element read
freed memory.

**What is generated.** For a subject that is a place
(`iron_hir_expr_is_place`), whose type has a `nocopy` part
(`iron_type_kept_nocopy_part`: an interface one of whose implementors is or
holds a `nocopy` object, also in a list, a map or a set of its own since
#2433, or an optional of one) and that is not itself what
a map lends, `hir_lower.c` marks the binding (`let.subject_lent`) and gives
the match a block of its own. `hir_to_lir.c` (`lower_lent_subject`) lowers
the binding as an operand that is kept for an operation (`note_operand`
with `HOLD_PLACE`, the hold of #2023, #2032 and #2088), where the operation
is the block of the match:

    Iron_Shape key = <place>;  Iron_Shape_lent_pin(&key);
    iron_match_hold(&<place>, &key);
    __type_match = <the value the hold yields>;
    ... the arms ...
    Iron_Shape_lent_unpin(&key);
    { void *p = iron_match_unhold(&key); if (p) { Iron_Shape_drop(p); ... } }

The binding is neither copied nor dropped. The ends of the hold and of the
pins are entries of the block's scope (`DROP_ENTRY_MATCH_UNHOLD`,
`DROP_ENTRY_HOLD_UNPIN`), so they run on every way out of the match. The
subject is written as the place that is held, once: `xs.get(i)` is read as
`xs[i]` (`match_hold_place`) and a computed index below another step is
evaluated into a binding first (`match_subject_index_once`), as for the
subject of an enum match (#2020). An element of a list of interface values
is held by its entry in the order of the list (#2033), which pins the list;
a place inside an element of a growable list pins the lists it is read out
of (`hold_subject_lists`). A table on the way to the subject stays pinned
for the block (`iron_hir_scope_map_loans`).

The hold is taken whether or not the place is private (`place_is_private`):
an arm may name the place and assign it, and no rule of the checker reads a
type match on a place as a view (`note_match`, `borrow_operands.c`: "a
match on a copy"). `prune_match_holds` removes it where the arms can
release nothing; the tests of the arms (`$is:`) lie between the hold and
its ends and count as releasing nothing there
(`type_match_lent_quiet.iron`).

**What it does to a program.** One `drop` for each object. An arm that
replaces the subject goes on reading the value it matched, which is parked
until the match ends. Two things stop that ran before, both only for a
subject of such a type: an arm that grows, shrinks or replaces a list the
subject lies in, and a method called on the place that grows or frees a
buffer the value owns. Before, the arm read a clone when the value was of
a copyable implementor (and a twice owned object when it was not).

**Held or copied, never lent without a keeper.** A binding that is not
dropped and reads a place nothing holds would read freed memory where the
arm replaces the subject, also for a value of a copyable implementor,
which was read out of a clone before. So `lower_lent_subject` lends only
what is kept, decided before anything is lowered, and answers `false` for
the rest, which is then lowered as the copy it was:

- *Held:* a place with an address (`operand_place_has_address`) or an
  element of a list of interface values. `xs.get_unchecked(i)` on the way
  is read as `xs[i]` (`lent_subject_indexed`; the index is then checked).
  An optional place narrowed by a null check (`if l.sh != null { match
  l.sh`) is held as the optional, and the binding is the value in what the
  hold yields (`__type_held`).
- *Lent without a hold of its own,* because something else keeps the
  value where it lies. What the value owns is still kept from its bytes
  for the match (`$lent_pin`, ended by `DROP_ENTRY_LENT_UNPIN`), so a
  buffer that is freed or moved in place (a method of the object around
  the subject that the arm calls) stops the program at the pin instead of
  leaving the arm with it:
  - a part of what a map lends (`m.get(k).shape`): the table stays pinned
    for the block of the match;
  - a part of the binding of an arm of a type match that was itself lent
    its subject (`match b.o { Wrap(w) -> match w.inner`): it lies in the
    value that match holds (`view_vars` value 3);
  - a part of the binding of an arm of a type match on a local that is
    read through a held view (`lower_type_view`: a variable a closure
    shares, a `var` parameter, a `for` variable with an element to name):
    a value replaced in the local is parked for that arm
    (`type_view_owner`, 2);
  - a part of the binding of an arm of a type match on a parameter of
    interface type given by value: the function cannot assign it, and
    every caller lends an interface value from a place it holds;
  - a part, reached through fields, of a parameter of object or tuple
    type given by value that the caller keeps by what it owns (#2433,
    `subject_in_kept_parameter`): of a named function
    (`place_is_kept_parameter`, which #2431 made true of a value whose
    only part that is never copied lies behind an interface value) and of
    a lambda (`lambda_lent_params`). The function has the bytes of the
    caller's place and cannot assign them, so a hold in it would catch
    nothing; the caller pins or counts what they own and guards a part
    whose release runs a block, wherever the call may change a place that
    is not the function's own. What runs a lambda is a call of the program
    through a function value, which keeps its operands as any call does,
    or a stage of a list, which keeps the element for the round wherever
    something else can reach the list (`lower_list_stage_loop`, #2623). A
    program that replaces the caller's place while the call runs stops at
    that keep, with the match or without it. Not a parameter that a lambda
    inside the function has captured (`place_in_unkept_param`): the lambda
    may run after the call. (A capture by value of such a parameter is
    E0286 today; the test is for a capture that is not a copy.)
  - a part of a parameter of a lambda of any other kind a named function
    is lent in the same way (#2433, the second change): an interface value
    given by value (read through the arm of a type match on it,
    `type_view_owner`), a list or a map, which the caller pins and whose
    elements the function holds where they lie, and a `nocopy` object,
    which is given by address and is the caller's place. A lambda has the
    callers a named function has once it is used as a value, and those
    keep an argument by its kind whoever is called: `operand_needs_hold_for`
    answers `HOLD_YES` for every operand read from a place that is not
    private when the callee is a function value (`unknown_code`), and a
    stage of a list is lowered as its loop, with the same keeps, wherever
    the list is not private (`list_stage_needs_loop`). A private place is
    one the lambda cannot name: a variable it captured is shared and not
    private. So `unkept_params` holds the parameters of a lambda only
    where it holds those of a named function (a value that is copied,
    whose copy nothing keeps), and `value_params` holds both.
- *Lent with another place held in its stead* (`hold_cover_place`), where
  the subject is read through a binding that has no address the hold can
  be given and the place that binding views is one only a statement naming
  it can replace. The every build `E0377` knows the bindings of the match
  around and not the binding of a type match on a part of one, so the
  inner match holds the outer subject for its own block:
  - a part of the binding of a pattern of an enum match on a private place
    (`view_of_private_subject`, `view_vars` value 2): the enum is held.
    A place that cannot be written a second time (an element at a
    computed index, `ss[at(k)]`; a field of a local read as one of its
    implementors by the arm of a type match around, `match o { WS(ws) ->
    match ws.s { Slot.Full(h) -> match h.sh`) is held where the enum
    match read it (`view_subject_places`, the value `match_scrut_place`
    of the function that evaluated it, #2433): `E0377` lets no statement
    between the two matches replace it while the binding is read, and the
    lists it lies in are pinned for the arm;
  - a part of the binding of an arm of a type match on a local that owns
    its value (`type_view_owner`, 1): the local is held.
- *Copied and dropped, as before the change:* a part of a parameter of a
  function the compiler makes that is not a lambda (the body of a `spawn`
  or of a parallel `for`); a part of the binding of a pattern
  whose enum match keeps nothing for the arm (`match_arm_kept`, `view_vars` value 4:
  the variable of a loop that nothing keeps for its round, a subject read
  out of such a parameter) or of a view that is no pattern's; a part of
  what a `get` at an index that cannot be written twice hands out. A
  value of a `nocopy` implementor is still dropped twice in these.

**The binding of an enum arm that is kept without a hold (#2433).** The
arm of an enum match views a value that is kept (`view_vars` value 1)
when the match holds its subject, and also (`match_subject_kept_binding`)
when the subject is

- the binding the match owns a temporary in (`match make() { ...`,
  `__match_subj`): no statement can name it and it is dropped when the
  match is left;
- the variable of a `for` loop of the function, or a part of it reached
  through fields and elements of arrays of fixed size, whose bytes stay
  good for the round (`for_vars_kept`): the round keeps the element
  (`keep_for_round`), the loop reads a copy it owns (`loop_copy_kind`) or
  a temporary list or array it owns, or the list is a part of a `val` of
  the function, which nothing can change.

A type match on a part of such a binding takes the hold of #2397 at the
arm's own bytes and the pin of what the value owns, as under an enum match
that holds its subject.

A hold of a part of the binding of an enum arm (`h.shape` under `match
self.slot { Slot.Full(h) -> ...`) is taken at the arm's own bytes and
catches nothing by itself: the value is kept by the hold the enum match
has on its subject, which is why the subject is lent only when that match
keeps it (`match_arm_kept`). The pin that comes with the hold is what
stops a change in place.

**The `defer` blocks of a round (#2433).** A `defer` block in the body of
a `for` loop is lowered where the round ends, and reads the variable as
the statements of the round do. What is known of the variable
(`for_elements`, `for_var_elements`, `for_vars_kept`, `for_vars_unkept`)
was forgotten before those blocks were lowered, so a match in one was
lowered as a match on a variable nothing keeps: the binding of the type
match was a copy that is dropped. The entries are removed after the
blocks. The keeps of the round are entries of the same scope that were
pushed before the `defer` blocks and end after them.

**A loop over a part of a temporary (#2433, #2664).** `for s in get()`
with `get()` returning a `shared` list, `for s in make().row` behind a
handle, `for s in grid()[0]` and `for h in mkshelf().xs` with an array of
fixed size read their list out of a temporary. A list that cannot be moved
out of where it lies was cloned (`take_from_owned_temp`) and the bytes of
an array were copied, and the temporary was released before the first
round. The copy glue leaves a `nocopy` implementor, a lock and a `Box` as
they are, so the loop's copy owned each of them a second time: the `drop`
block ran once for the copy and once for the list (with no match in the
body at all), and the elements of the array were read after the temporary
had released them. Where the element type cannot be copied
(`iron_type_kept_nocopy_part`, `iron_type_lent_part`) `hir_lower.c` now
binds the temporary at the root of the iterable in a block around the
loop (`__for_owner`, as the loop over a map in a temporary does, #1572)
and the loop runs over the part of that binding: the program
`val t = get()` followed by `for s in t`, which pins the list, keeps the
element for the round and releases the temporary once, on every way out
of the loop. A body that grows or clears a shared list it loops over in
this way stops at the pin of the loop, as it does for a loop over a
binding; before, it ran on the clone and dropped the tokens twice.
Elements that can be copied are read out of the copy as before.

What is bound is the value at the root of the iterable when it is the
result of a call or a value built where the loop is written (a `shared`
or `heap` object, a constructor, a literal: `for s in (shared Bag(0)).l`,
`for s in [mk(0), mk(1)][0]`). The iterable itself is bound when it keeps
its elements in its bytes (an array of fixed size or a bounded vector a
call returns, `for h in pair()`, #2664) or is a literal: the loop took the
bytes for a temporary nothing kept for the round, and a type match under
an enum match in the body read a copy and dropped it. A list a call
returns stays the loop's own temporary. Not covered: what `get` on the
guard of a lock lends (`for x in g.get().xs`, #2579), which is not a
temporary and is not bound.

**An implementor that keeps the object in a list (#2433).** The subject
of a type match was lent only where `iron_type_nocopy_part` answered,
which does not look into a list, a map or a set. An interface whose
implementor owns a list of interface values that hold a `nocopy` object
(`object Row impl Group { var xs: [Shape] }`) was matched through a copy:
the copy cloned the list element by element, each token with it as the
bytes it is, and the `drop` blocks ran for the clone and for the place.
`hir_lower.c` asks `iron_type_kept_nocopy_part` instead, the question a
capture asks (#2400). Nothing else changes: the subject is lent by the
rules above, and one nothing keeps is copied as before.

A part of the value that is replaced where it lies (a method of the
interface that assigns a field holding the `nocopy` object) is the case of
#2320 for every hold of an interface value. A subject whose values can all
be copied is a copy as before, except one read with `get` out of a list,
which is still a view with nothing to keep it (#2409).

**A hold that is removed and the loads of its result.** The binding is a
slot the result of `$match_hold` is stored in, and `ssa_rename_recursive`
points the entry of every load of that slot at the stored value. When
`prune_match_holds` removed the hold (`iron_lir_hold_yield_place`) the
loads were left answering for a call without a type, and the read of a
field of the arm's binding was emitted as a C cast of a struct. Each load
answers for itself again. A call that is lent an operand never stores the
result in a slot, which is why this had not been seen.

An implementor that holds a lock is the same case (#2399): the binding's
drop destroyed the `Mutex` the place went on using.

Evidence: `tests/integration/type_match_lent/` (38 programs: with the
compiler before the change 36 drop a token twice or read freed memory and
the two with a `Mutex` read a freed lock; one more program stops at the
pin of its list. Since #2310 an arm may grow the list its subject lies
in, as a callee that was lent the element may, and the pin is the one of
an element lent by value: `split_list_changes.iron` and
`elem_list_changes.iron` run, `stops_element_removed.iron` and
`stops_list_cleared.iron` stop) and `type_match_lent_quiet.iron`, run in the default,
release, debug and unoptimized builds under valgrind with leak checking by
`type_match_lent_memcheck.sh`.

### Elements that move inside a bounded vector (#2045)

A bounded vector keeps its elements inline, so a hold on one of them, or
on a place inside one, goes by an address in the vector: the place of an
interface value lent to an operation (#2023), the subject of a match
(#1994), the element a `for` loop is reading in an arm (#2136), the
binding of a type match arm that is a `var` parameter given the element
(#2019). `remove` and `insert` shift the elements behind the index with
one `iron_mem_move` that looked at no hold. Measured on main (0d7e660f)
with valgrind: the lent interface value stopped at the pin of a list it
owns (the rule above); a match on the element and a `for` arm read freed
memory once the element was assigned where it went (13 programs: an enum
and an interface value, `remove` and `insert` before the element,
`remove` and `pop` of the element itself); the view of a `var` parameter
read the element that took the place as the type the arm had matched (a
segmentation fault when that one was another implementor).

What the generated code does now (`emit_bvec_method` in `emit_c.c`, for a
vector whose element type keeps an interface value or an enum with
payloads inline, `iron_type_stores_held_place`):

- **The elements that shift keep their holds.** After the `iron_mem_move`,
  `IRON_MATCH_SHIFTED(from, to, size)` moves every armed hold whose place
  lies in the bytes that moved by the same distance. A view whose binding
  lies in those bytes is moved with it (its binding, the arm's pointer,
  and the generation of the pointers made from it ends, as when the value
  is parked); the view of a `for` variable reads a copy outside the
  vector and stays. One relaxed load when nothing is held. It is not
  `IRON_MATCH_MOVED`, whose values are about to be released from a copy:
  that one leaves the arm's pointer where it is.
- **The element that is handed out may not be held.** `remove(i)` and
  `pop()` give the element to a new owner, which releases it at an
  address no hold knows, or keeps it: the value cannot be followed, the
  case of `take()` (#1473). `IRON_HANDOUT_CHECK` stops the program with
  `remove() of an element that is in use` (`iron_element_held_panic`)
  when an armed hold lies in the element. Stopping only when the new
  owner releases the value would need the pins of #2032 on every hold;
  the arms have none.
- `clear()` and the replacement of the vector release each element where
  it is, which parks it. `reverse()` is #2020. `sort` is not offered for
  an element type that can be held.

Programs that ran and no longer do: one shape, an interface value lent
by value whose callee removes that very element and keeps it alive
(`handed_out_lent_remove_kept`); it is `E0377` where the checker runs.

Fixtures: `operand_kept/kept_interface_bounded_moved` (7 calls),
`match_held/bounded_vector_moved` (10 arms), `operand_kept/handed_out_*`
(4 programs), `test_runtime_match_hold` (4 tests of the shift), and
`tests/integration/bounded_moved_sweep.py` (`test_bounded_moved_sweep`):
every sequence of one or two of `remove`, `insert`, `pop`, `push`, an
element assignment and `clear()` on a vector of three, against each of
five readers, with the output a model predicts (2215 scenarios) or the
stop (106 sequences, 30 run), under valgrind with leak checking. Main's
compiler fails all five programs of it.

### Elements that change places where they are (#2020)

The hold goes by the address of the place, and the pin of a list by the
address of its buffer. Three things moved a held value to another address,
or released it from one, without either seeing it. All three read freed
memory in a default build before the change.

**`reverse()`.** The buffer stays, so the pin does not stop it, and it
must not: a loop that reverses its list reads valid memory. The reverse
tells the holds instead (`IRON_MATCH_REVERSED(base, count, size)`,
`iron_match_reversed_slow` in `iron_heap_track.c`): every armed hold whose
place lies in the `count` values at `base` moves with its value, from
index i to count - 1 - i, at the same offset inside the value. A view
whose binding lies in the value (a `var` parameter given the element)
moves too, binding and pointer, and the generation of the pointers made
from it ends, as it does when the value is parked: the old address has
another value. The view of a `for` variable reads the variable and stays.
One relaxed load when nothing is held. It is called by

- `Iron_List_<T>_reverse` (both copies in `iron_runtime.h`), through
  `IRON_LIST_REVERSING`, which also stops when an interface value in the
  range is the receiver of a running method (the method would go on with
  the bytes of another implementor; a fixed array and a bounded vector
  already stopped there, #2105) and ends the pointers made into the
  payloads of the values (`iron_payload_replaced`). The three are behind
  one test of three counters, and out of line
  (`iron_list_reversing_slow`): a reverse with nothing pinned, pointed
  into or held costs 11 instructions more than before (callgrind,
  `--release`, a million reverses each of a list of 8 integers and of a
  list of 4 enum values: 111,205,206 instructions before, 133,205,209
  after);
- the reverse of a fixed array and of a bounded vector (`emit_bvec_method`,
  `emit_c.c`), for an element type that can be or hold a held place
  (`elem_holds_place`);
- the reverse of a list kept in columns (`emit_structs.c`), once for each
  column, or once for the elements when the list keeps whole elements;
- the reverse of a list of interface values (`emit_split.c`), over the
  order index: the entry of an element in it is the address its hold goes
  by.

The sorts need nothing: `sort` exists for numbers and `String` elements
only (`typecheck.c`), neither is held by its place, and no place lies
inside one. A sort of anything else has to tell the holds where each
element went before it is added.

**The assignment of an element of a list kept in columns.** The old
element is put together out of the columns into `__old_elem` and released
from there. `$match_moved` is now emitted for it as
`Iron_List_<T>_moved(list, i, &__old_elem)`, which moves the holds member
by member, each from its address in its column (`IRON_MATCH_MOVED` per
member; one call for the element when the list keeps whole elements).

**A subject whose place has a computed index inside it.** The place of
the subject is written a second time in two cases, and neither was done
when an index on the way would have run twice. `xs.get(i + 1)` hands the
element out by value, and its hold is taken on `xs[i + 1]`: it was not
held. The lists a subject is read out of are pinned for the arm
(`match_subject_lists`), each evaluated again where the subject was: the
list of `gs[f()].rows[0]` is `gs[f()].rows`, and it was not pinned, so a
`remove` under the arm moved the matched element away from its hold. The
index is now evaluated once, before the subject, into a binding
(`__match_at`, `match_subject_index_once`), and the subject, its lists and
its place are written with the binding. This is done only for a match
whose arm views a payload and whose subject has a `get` at a computed
index, or a computed index below another step into a list
(`match_subject_computes_inner_index`); `xs[i + 1]` alone is left as it
was, since its list is named without the index and its place is the
subject itself. The steps of the place may be `get`s themselves
(`gs.get(i).rows.get(k)`), and `get_unchecked` names its own place, as an
index does. The indexes run in the order they are written; the lists
between them are read after them, which only reads.

Evidence: `tests/integration/match_held/reverse_element`,
`reverse_fixed_and_bounded`, `reverse_columns`, `reverse_interface_values`
and `get_computed_index` (each reads freed memory, or stops at a pin it
should not meet, built by the compiler before the change; clean under
valgrind after, default and `--release`),
`iface_payload_pointer/receiver_list_reversed` (printed a field of the
other implementor before; stops now),
`compile_fail/borrow/match_view_pinned_computed_index` (read freed memory
before; stops at the pin now), the unit tests of the table
(`test_runtime_match_hold`), and the generated test's `matchmoved` area
(`prog_fuzz_borrow_matchmoved`, seeds 1-150 under valgrind: 51 of the 150
programs fail built by the compiler before the change, none after).

### The view an arm of a type match has of its subject (#2019)

The binding of an arm of a type match on a local binding is the binding
itself, read as the type the arm names (`hir_lower.c` lowers each use to
`CAST(subject)`): nothing is copied, so parking the replaced value is not
enough. After the replacement the arm would read the new value as the old
type: a list header out of three integers.

**What is generated.** `hir_lower.c` puts a statement first in each arm
that binds (`let.type_view`), which names the subject and lists the reads
of the binding. `hir_to_lir.c` (`lower_type_view`) lowers it to nothing
unless the subject needs a view (`type_view_needed`): a `var` parameter, a
binding a closure writes (`is_boxed`), a capture, a binding whose address
is taken. Then the arm gets

    T *_vN = <address of the subject>;                 ($match_view)
    iron_match_hold_view(_vN, &_vN, _vN, sizeof(T));
    ...
    { void *p = iron_match_unhold(&_vN);                ($match_unview)
      if (p) { T_drop(p); iron_match_parked_free(p, _Alignof(T)); } }

and a slot that refers to `_vN` the way the slot of a `var` parameter
refers to the caller's variable (`alloca.reference_param`, here the value
of the `$match_view` call and not a parameter), and the reads of the
binding are pointed at that slot. Everything a `var` parameter can do as a
place the view can do: a read, a field's address, a readonly method. `T`
is the interface type or its optional.

**The runtime.** A view is an entry of the table of #1994 with the address
of `_vN` as its key and as the pointer to move. When the interface value
at the held address is released (`Iron_<I>_drop` starts with
`iron_match_park`; an optional's drop goes through it, and its value is
its first member), the whole binding is copied into the parked block and
`_vN` of every armed view of that place is moved to the block. So:

- until the replacement the arm reads the variable in place: a change a
  method makes inside it is seen through the binding, as the manual says;
- from the replacement on the arm reads the value it matched, as the type
  it matched; a new read of the variable sees the new value;
- the parked value is released when the last arm that read it ends.

An interface none of whose implementors releases anything has no drop
glue of its own, and neither has an object that holds one: nothing would
run where the value is released. So an interface that some arm of the
program views has drop glue whatever its implementors own
(`Iron_IfaceEntry.viewed`, set by `emit_mark_viewed_ifaces` before any type
is emitted, read by `iface_entry_needs_glue`), and so has every type that
holds one. The release is then one path for every route to the value: an
assignment of the binding, of the field, the global or the fixed array
element a `var` parameter was given, of the whole object, tuple or array
around it. An arm reads `5 100` and not the fields of the new value under
the old names (`plain_data.iron`, `held_in_a_value.iron`). A program
without a view is generated as before. A library and the program that
links it are two builds, and neither sees the arms of the other: an
interface both know (`library_abi`) has the glue in both, so a release in
the library's code parks the value for an arm of the program's.

**An element of a list.** A `var` parameter may be given an element, and
a function value may assign that element. A list of optionals, or of
objects that hold the value, releases the old element out of a copy
(`$match_moved`): the hold follows it there and so does the binding the
view parks (`iron_match_moved_slow` moves `base` with the place; before,
the bytes parked were those of the new element). A list of interface
values keeps its elements by implementor and lends one by its position
(`IronIfaceRow`): there is no address the release goes by. The view of
such a subject is held by the element's entry in the order of its list
(`<I>_view_place`), which stays where it is while the list is lent, and
`Iron_SplitList_<I>_set` hands the element over as an interface value
that owns it (`iron_match_park_value_slow`) instead of releasing it; the
text is generated only for an interface some arm views and whose elements
are lent. Until then the arm reads the element where the list keeps it,
also after another element's replacement moved it. `<I>_ref_<T>` resolves
a position to the element (before, a field of the binding read through
its address, `c.marks.sum()`, read the descriptor as the object: 0 for
6, with or without a replacement). `reverse()`, `insert`, `remove`, `pop` and
`clear` of such a list stop at the pin the caller holds
(`list_element.iron`).

**The variable of a `for` loop (#2192).** The variable of `for x in xs`
is the bytes of the element, copied without a retain: what it owns is
released where the element is. It is a local that no closure writes and
whose address is not taken, so it took no view, and nothing in the loop
has to name it for the element to be replaced: a function the arm calls
assigns it (`xs[i] = ...` on a global, on a list given to a `var`
parameter, on a field of the receiver), and the arm read what was freed.
The arm of a type match on such a variable takes a view with two
operands, `$match_view(variable, element)` (`type_view_for_element` in
`hir_to_lir.c`):

    T *_vN = &x;
    iron_match_hold(<place of the element>, &_vN);            /* an element with an address */
    /* a list of interface values: nothing where the round keeps the variable, else */
    iron_match_hold_view(&list._order[i], &_vN, _vN, sizeof(T), &_vN_vg);

The element is named by the loop's own values (`ForVarElement`: the list
value the loop took when it started and its counter), and there are two
forms, by whether the element has an address:

- an element with an address (a list of optionals, an array of fixed
  size, a bounded vector, a view) takes the place hold of #1994: an
  assignment to that address parks what it would have released until the
  arm ends, and the arm goes on reading the variable, whose bytes stay
  those of a live value. Nothing is copied and the pointer of the arm
  never moves. If the element was moved inside its container before the
  assignment, the hold goes with it and parks the value at the address
  the element went to: `reverse()` (#2020), and a bounded vector's
  `remove` and `insert` (#2045). The arm reads the variable all along,
  never the element. An
  array of fixed size or a bounded vector is read by the loop out of a
  copy of its own, so the place is the storage the loop's list names,
  where reading that again only reads (`match_place_reads_only`);
- a list of interface values has no one address for an element (each
  implementor has its column). Where the program assigns an element of a
  list of that interface, the loop keeps the variable for the round
  (`$round_hold`, #2218, below): an assignment of the element parks the
  value the round started with until the round ends, which is after the
  arm, and the variable goes on naming it. There the arm reads the
  variable and holds nothing of its own (`emit_view_left_to_round` in
  `emit_c.c`: the pointer is set, the end of the view ends the pointers
  made from it), and the pointer of the arm never moves.

  Until #2493 the arm took a hold of its own in that case too, by the
  element's entry in the order of the list
  (`iron_match_hold_view(&list._order[i], ...)`), and its pointer
  followed the value there when the element was assigned. A hold by the
  entry is a hold of whatever the entry has when the hold is taken. A
  round that had already replaced its own element
  (`chg(i); match x { Square(q) -> { chg(i); q.tag } }`) entered the arm
  for the value it started with, which was parked, while the entry held
  the new value, of another implementor: the second replacement parked
  that one for the arm and moved the arm's pointer to it, and the binding
  read a `Dot` as a `Square` (a wrong value, or a segmentation fault where
  the layouts differ; the same for a second `match x` started inside the
  arm after the element was replaced, for a replacement by the same
  implementor, and for implementors that own nothing). The fact the arm
  needed, that the element is still the value the variable copied, is
  the one the hold of the round has, and a round that keeps its variable
  makes the arm's hold unnecessary.

  Where no code of the program assigns such an element the round holds
  nothing (there is no `Iron_SplitList_<I>_set` to hold against). The
  arm then keeps the hold by the entry it had (`iface_elem_viewed`,
  `note_viewed_element` in `emit_split.c`); nothing can replace the
  element there, since an interface a library knows counts as assigned
  in the program too (#2546, "Across a library boundary" below), so its
  round keeps the variable. The library case of
  `type_match_view_for_memcheck.sh`
  holds both: a program that assigns nothing and one that assigns too
  are left to their rounds (before #2493 the second read the element the
  library put there as the matched type and ended with a segmentation
  fault).

The read of the element that names the place is not emitted
(`emit_note_view_places`): it would copy the element, and for an array of
fixed size the whole array, on every round.

No view is taken for the variable of a loop over a temporary (the list is
the loop's own), over an unordered list (which has no element to assign,
`E0329`), and for an array of fixed size reached through a call or a
computed index, which cannot be named again, or lying in the variable
of an outer loop or in the binding of a match (`for row in grid { for x
in row`), which is itself a copy. An arm that can release
nothing cannot release the element: `prune_match_holds(module, true)`
(`lir_optimize.c`), by the fact that removes the hold of an enum subject,
turns the view into `$match_alias` (the pointer is set, nothing is held)
and its end into `$match_unalias` (the pointers made from the view end,
as they do for a view that is held). It runs before the pins of the loops
are looked at, and neither call counts as a change of a list, so a loop
whose arms only read keeps losing its pin. An interface whose views all
ended up this way is not marked viewed (`emit_view_is_alias`): its
release looks for no hold, as before.

What this does not reach, each accepted by a default build as before:

- the variable itself read after the element was replaced
  (`chg(); println(x.area())`, or a second `match x` under the first)
  when no arm holds the element at that point: an arm whose binding is
  not read holds nothing (#2136; not so for a list of interface values,
  whose round keeps the variable, #2218);
- a later round of a loop over an array of fixed size, which reads its
  element out of the copy the loop took when it started (#2136; the loop
  has held the places of those elements since, "The copy a loop over an
  array owns");
- a method of the element that replaces a part of it in place, called
  through the interface by a function the arm calls (#2135);

(A library that assigns an element of a list of interface values the
program views was on this list until #2546: "Across a library boundary"
below.)

A pointer made from the binding follows the rule of the next paragraph
where the view moves (the hold by the entry, in a build that assigns no
element): made while the view is at the variable it ends when the element
is parked or the arm ends, whichever is first. Where the variable is
never left (an element with an address, and a list of interface values
whose round keeps the variable) the pointer is a pointer to the variable
and is good until the arm ends, also after the element was replaced
(`runs_for_variable_made_before.iron`; until #2493 a pointer made from the
binding of an arm over a list of interface values always ended when the
element was parked).
Before, such a pointer read after the arm read the variable, which lives for the round; it now stops with
"stale pointer dereference" (`stops_for_variable_after_the_arm.iron`).
With the checker on that read is `E0376` as before: the binding is the
arm's.

Cost: see the pull request of #2192 for the instruction counts. An arm
that keeps its view pays the two short critical sections of the pin lock
named below, once for each round that enters the arm.

Evidence: `tests/integration/type_match_view_for/` (20 programs; 12 read
freed memory before #2192, one reads plain numbers, one is a loop over a
view, and the six `replaced_before_*` programs are those of #2493: with
the compiler before it four print the values of the element that
replaced the round's and two end with a segmentation fault),
run in the default, release, debug and unoptimized builds under valgrind
with leak checking by `type_match_view_for_memcheck.sh`, which also
requires that `type_match_view_for_quiet.iron` holds no view, that no
arm of these programs holds an element by its entry in the order of a
list, and runs the library case named above; the
generated test's `typefor` area (`prog_fuzz_borrow_typefor`, seeds of its
own, run under valgrind) and its `typeearly` area
(`prog_fuzz_borrow_typeearly`, #2493: the round replaces its element once
before the match starts; of its 120 programs 102 read the wrong element
with the compiler before the change).

**The variable itself, over a list of interface values (#2218).** An
implementor too large to lie in the interface value is kept in its column
and the variable pointed at it there. An assignment of *another* element
that gives it another implementor takes that element out of its column,
moves the column's last element into the slot, and may hand the freed
slot to the next value that arrives (`Iron_SplitList_<I>__detach`, `_set`):
the variable, and the binding of a type match on it, went on to read a
different object. Nothing was freed, so nothing reported it.

A loop over such a list that other code can reach keeps its variable for
the round (decision A of #2136, for these lists). `hir_to_lir.c` marks the
read of the element (`index.for_element_copy`) and holds the element for
the round, `$round_hold(element, key, variable)` on entry and
`$round_unhold(key)` on every way out (`key` is a slot of the loop that
names the round):

    if (iron_recv_row_is_pinned(&list.circle_items[idx]))    /* see below */
        x = (I){ .tag = T, .data.Circle = &list.circle_items[idx] };
    else { _fcN.Circle = list.circle_items[idx]; _fcpN = &_fcN; _fcnN = sizeof(Circle);
           x = (I){ .tag = T, .data.Circle = &_fcN.Circle }; }
    iron_round_hold(&list._order[i], &key, _fcpN, _fcnN);
    ...
    { void *p = iron_match_unhold(&key); if (p) { I_drop(p); iron_match_parked_free(p, ...); } }

- The copy (`_fcN`, a union of the implementors kept in columns, declared
  before any label) owns nothing and does not move, so every pointer made
  from the variable (a parameter given it by value, a receiver, the view
  of an arm) stays good whatever happens to the columns.
- An assignment of the element itself parks the value it replaces until
  the round ends (the hold is by the entry in the order, as for the arm of
  #2192), and the copy goes on naming it: the round reads the value it
  started with, for an inline implementor too.
- A method that changes its receiver, called on the element by its
  position (`xs[i].grow()`, or `xs[i]` given to a `var` parameter and
  changed there), would leave the copy naming what the method released.
  Every such call on an interface some round holds an element of pins its
  receiver and ends with `IRON_ROUND_REFRESH(entry, element)`
  (`round_recv` in the call emitter): the rounds that hold the entry and
  whose element is still the one in the list are given the element again,
  and read what the method left, as they did when they read the column.
- A round that starts while such a method is running on its element finds
  the receiver pinned and reads the column, without a copy: the method
  goes on changing the element under the round, and its receiver pin stops
  whatever would move or replace the element (`IRON_RECV_ROW_CHECK` in
  `_set`).
- An implementor that lies in the interface value (a small one, and the
  only implementor of an interface whatever its size) is copied by the
  read into the variable itself, and the same method left the variable
  naming what it released: a String or a list of the element it replaced,
  the buffer a list of the element grew out of, the implementor of an
  interface value in a field (#2327). The hold is told where the variable
  is: `$round_hold(element, key, variable)`, written out as

      case T: _fcpN = NULL; _fcnN = sizeof(Square); x_value = I_from_Square(list.square_items[idx]);
      ...
      x = x_value;
      if (!_fcpN && _fcnN) _fcpN = (void *)&((I *)&x)->data;
      iron_round_hold(&list._order[i], &key, _fcpN, _fcnN);

  so `IRON_ROUND_REFRESH` copies the element into the bytes of the
  variable as it does into the slot of a column, and the round reads what
  the method left whatever the layout of the implementor (before, a
  number of a small implementor read after the method was the number the
  round started with, and that of a large one the number the method
  left). The slot of the variable is an argument of the hold, so it
  escapes (`compute_escape_set`) and every read of the variable after a
  call is a read of the slot; where the hold is pruned the variable is
  the value it is in any other loop. So it is where no code of the
  program lends an element of a list of that interface by address (a
  receiver that is changed, a `var` argument, `&`): no method can give
  the round its element again, and `iron_lir_prune_round_holds` leaves
  the hold its first two operands (the emitter asks the same question of
  the same instructions, `note_lent_element`, and fails the build with
  `round hold without its variable` if the two ever disagree). An implementor kept by column or
  with fields left out (`_Stor`) is not registered (`_fcnN = 0`): its
  element has no address a method changes it at.
- The same round for an implementor that lies in the interface value (a
  small one, and the only implementor of an interface whatever its size)
  had no pointer to read through: the read copied the bytes of the element
  into the variable, and the method went on changing the element through
  `self` (plain stores, in the method, in another method of the receiver,
  in a function it hands `self` to), so the variable named the String or
  the buffer the method released and showed the numbers the round started
  with (#2473). The read of the element now notes whether the element is
  the receiver of a method right now, and where it lies:

      case T: _frN = iron_recv_row_is_pinned(&list.square_items[idx]);
              if (_frN) _fdN = (I){ .tag = IRON_IFACE_REF | T, .data._iron_source = &list.square_items[idx] };
              x_value = I_from_Square(list.square_items[idx]);
      ...
      v = _frN ? I_read_ref(&_fdN) : x;          /* every read of the variable */

  `_fdN` is the form a `var` parameter of interface type is given
  (`IRON_IFACE_REF`), and `I_read_ref` makes an ordinary interface value
  of what it refers to, so nothing that is handed the value sees the
  form. Whatever addresses the variable instead of loading it is given
  `(_frN ? &_fdN : <the variable>)` by the one place that writes the
  address of a slot (`emit_receiver_addr`): the view of an arm of a type
  match (`$match_view`, `$match_alias`), a list of a narrowed variable
  handed to a built-in (`x.pts.sum()` under `if x is Square`), a closure
  that captures the variable. Outside such a round each of them is given
  the slot of the variable, whose bytes the end of a method gives the
  element again (#2327, `closure_reads_variable`). A closure reads a captured interface
  value with `<I>_borrowed_value`, which follows a row or an element
  descriptor to the value and makes no block for an implementor kept by
  pointer; a plain copy of the descriptor's bytes failed every type test
  and ran the last arm of a type match on the wrong implementor
  (`closure_type_match`, `closure_hands_on`; the same happened for a
  variable captured by its row, `IRON_IFACE_ROW`, which is what a round
  whose hold is pruned still captures). The variable of such a round is the
  element, whatever the layout of the implementor: it reads what the
  method left, and what would move or replace the element stops at the
  receiver pin, which outlasts the round
  (`for_round_iface_under_method_stops/`). The hold names the slot of the
  variable (`$round_hold(element, key, variable)`): as an argument the
  slot is not made a value of the function and no load of it is forwarded
  past a call, so each read of the variable is a load the emitter sees;
  where the hold is pruned the variable is the value it is in any other
  loop. An implementor kept by field or with fields left out (`_Stor`) is
  not lent by its position, so no method runs on it where it lies.
  `for_round_iface/inplace_under_method.iron` has both layouts in one
  list: the round of the small implementor showed `1044` where the
  number was `2044`, as the round of the large one showed all along.
- An interface none of whose implementors owns anything has nothing to
  keep alive, and its hold was not written out (`iface_needs_glue`). The
  hold is also what the end of the method goes by, and what holds the
  round to the value it started with once the element is assigned: a
  hold that was told of its variable (three operands) is written out for
  such an interface too, and its end frees the parked bytes without a
  drop (#2516). Before, `for x in xs { bump(i); x.n }` read the number
  the round started with when `Shape` had only implementors of plain
  numbers and no arm of a type match in the program viewed it (an arm
  that does marks the interface viewed, which gives it drop glue), and
  the number the method left otherwise.

- While such a method runs the copy still names what the element owned
  when the round started, and only code that was handed the variable can
  read it there (#2328): a callee given it by value, or given the binding
  of a type match on it, a readonly method called on it, a method called
  on the element itself with the variable as an argument, a later argument
  of a call that was given it. Each of these hands the copy down through a
  call that keeps the parts of the value it lends for as long as it runs
  (#2032, #2088: a String, a handle and a function value are retained; a
  list, a map, a set and what an object, an optional or an enum payload
  owns are pinned). So the callee reads the value as it was at the call
  where the method replaces a part that is retained, and the program stops
  with the panic of the pin where the method grows or replaces a part that
  is pinned. It does not read freed memory, and it stops only at a change
  that frees a part the copy names. A closure cannot
  capture the variable (E0328). With the checker on the program is E0377
  (#2289).

Both the hold and the copy are removed where no instruction of the round
may change a place that is not a local of the function
(`iron_lir_prune_round_holds`, by `shared_change.h`), and neither is
written for an interface whose list elements no code of the program
assigns (`iface_elem_assigned`: no `_set` helper exists, and what takes
an element out or moves one stops at the loop's pin). A loop over a
temporary and over an unordered list keeps nothing.

**Across a library boundary (#2546).** A library and the program that
links it are two builds, and each emits the struct and the helpers of a
list that crosses between them. Everything above is decided per build
from facts about its own code (`emit_prescan_split_collections`): whether
some code assigns an element (`iface_elem_assigned`: the `_set` helper,
the round's copy and hold), lends one by address (`iface_elem_lent`: the
element given by its position, the receiver pin, and the third operand of
the round's hold, `iron_lir_prune_round_holds`), or holds one for a round
(`iface_elem_round`: the parking text of `_set`, `IRON_ROUND_REFRESH`
after a method that changed an element where it is). What one build does
says nothing about the other, so:

- a library that changed an element in place (`xs[i].grow()`, the
  element given to a `var` parameter) under the program's loop never gave
  the round its element again, and the program, which lent no element
  itself, had taken no copy to give it to: the loop variable read the
  String the method released (the program of the issue);
- a library that replaced an element parked nothing for a round or an arm
  it did not see, and a program that assigned no element had no round
  hold at all: the variable and the binding of an arm read freed memory,
  or the new element as the type the arm matched;
- the same with the sides exchanged: a loop or an arm of the library that
  runs a function of the program which changes the element.

An interface both builds know (`iron_lir_iface_crosses_library`: every
interface of a library archive, and in a program every interface that a
library's stub declares; the same test as `Iron_IfaceEntry.library_abi`,
which already fixes the layout of its lists and gives it the glue a
parked value needs) now has the three facts in both builds whatever each
build's own code does, and the prune pass keeps the third operand of a
round hold for it.

One thing is still asked of the build's own code alone
(`iface_elem_lent_here`): the stop of a `push` or a `reverse` of a pinned
list, which a build has where its own code lends an element by position
(`IRON_LIST_GROW_CHECK` before the call, `emit_c.c`). A program that lends
no element may push within the capacity of a list and reverse it under a
loop over it, and the checker accepts the reverse; a first version of
this change gave the program the stop because the library might lend, and
stopped such programs (found by probing: 14 shapes, among them the split
of `for_round_iface/reverse_then_assign.iron`). The library's own code has
the stop where it lends. What this leaves as it was before: an element
that the library lends by position to a `var` parameter of its own while
a function of the program reverses the list is not stopped, and the
parameter then names the element that came to that position (the
one-source build stops; no memory error, #2885; the one-source form of
the question is #2884).

Nothing else changes: the round hold is still taken
out where nothing the round runs may change a place that is not a local
of the function (a call of a library function is such a change), and an
interface declared by the program is generated as before, with or
without a library linked.

Cost: a program that loops over a list of a library's interface, and
calls something in the round, now takes the round's copy and hold where
it took none; a library pins the receiver of every changing method called
on an element by position and refreshes afterwards. A program without a
library, and its interfaces of its own, generate the same C as before
(corpus comparison in the pull request).

Evidence: `library_iface_elements_model.py`
(`test_library_iface_elements_model`) generates programs in which the
library changes and replaces elements and the program reverses the list
under its loop, and compares what each prints with a model of the rule
(the variable of a round is the element the round started with): seeds
1 to 120, 91 run to the end and 29, which lend an element themselves, are
stopped at a reverse as in one build; main's compiler fails at seed 4.
`tests/integration/library_iface_elements/` (20 programs
written by `generate.py`, which states the matrix: kinds of list by
readers by changes, against a library that only changes elements and one
that only reads them) in four builds under valgrind with leak checking,
by `library_iface_elements_memcheck.sh`; the expected output of each is
what the library's source and the program print as one program. Main's
compiler fails 13 of the 16 that run to the end: 11 read freed memory,
one prints the numbers the round started with, one is stopped. Four of
the 20 stop as they do within one build: one at the pin of the loop, and
three where a method writes inside the list of a value that a call on
the other side of the boundary reads by value (#2384: the record and the
question are emitted per interface and per method, so they meet across
the boundary in both directions).

Evidence: `tests/integration/for_round_iface/` (25 programs) in four
builds under valgrind with leak checking, by
`for_round_iface_memcheck.sh`, which also requires that the two quiet
programs hold and copy nothing; `test_runtime_match_hold` for the
refresh.
`tests/integration/for_round_iface_handed/` (34 programs, #2328) in the
same four builds under valgrind, by `for_round_iface_handed_memcheck.sh`:
10 read the value as it was at the call and 24 stop at the change (the
four whose implementor is `nocopy` stop when the method is entered, #2391).
`tests/integration/for_round_iface_inline/` (14 programs, #2327) in the
same four builds under valgrind, by `for_round_iface_inline_memcheck.sh`:
11 read freed memory before, each reads what the method left; the script
also requires that the hold is told of the variable and that the known
gap still reads freed memory. The two `owns_nothing*` programs are those
of the paragraph on an interface that owns nothing (#2516).
`tests/integration/for_round_iface_under_method/` (18 programs, #2473) in
the same four builds under valgrind, by
`for_round_iface_under_method_memcheck.sh`: 15 were accepted in the
three modes and read freed memory before, 2 ran the wrong arm of a type
match inside a closure, 1 keeps the closure capture as it was; each
reads the element where it lies; the two programs of
`for_round_iface_under_method_stops/` stop at the receiver pin. With the
checker on each is E0377 at the call that runs the method ("The clashes
of a call through an interface", below).

**A pointer made from the view** (`emit_place_gen`) refers to what the
view is at when the pointer is made, and its generation says how long
that lasts (#2024):

- made while the view is at the subject, it refers to the subject, read
  as the type the arm matched. That is good until the subject takes
  another value or the arm ends, whichever is first, and no generation
  that existed says so: the subject's own (the cell of a variable a
  closure writes, the caller's place for a `var` parameter) outlives both,
  and a pointer that carried it read the new value as the old type, in
  the arm after the replacement and after the arm too (the subject is
  replaced when no arm holds it). So the view keeps a generation of its
  own for these pointers (`uint64_t _vN_vg`, next to `_vN`): made for
  the first of them (`iron_match_view_gen`, a slot of the generation
  table, nothing for an arm that makes no pointer), ended by the runtime
  where the value is parked (`match_park` ends it for every armed view of
  the place, after it gave the lock back, since ending a generation a
  running method pinned panics) and by the arm when it ends
  (`iron_match_view_gen_end`, first thing in `$match_unview`). The next
  read through such a pointer stops with "stale pointer dereference";
- made after the value was parked, it refers to the parked value and
  takes the generation of the arm's scope: the parked value lives until
  the arm ends, and a read after that stops as a dangling pointer
  (`type_match_view_stale.iron`). `scope_place_root` gives the view the
  scope of its arm.

`var_param_root` does not follow a view to the parameter it starts at:
the pointer no longer takes the parameter's generation, so the caller
hands none over for it.

What this changes for a program that never replaces the subject: a
pointer made from the binding of an arm with a view and read after the
arm stops, where it read the variable before. The binding is the arm's;
with the checker on the read is E0376 as before. A subject nothing else
can reach takes no view, and a pointer made from its arm's binding is a
pointer to the variable, good as long as the variable
(`runs_private_subject.iron`); a statement that replaces the variable
while the pointer is still read is the every-build E0377.

The checks of such a pointer are kept by the rules that keep any check
(`POINTER-SAFETY.md` I6): the place is a cast of the view, which is no
own-frame place, and a second check is dropped only when nothing between
the two can end storage. A replacement is a store of an interface value
or of a value that holds one (a barrier in the function itself) or a
call; a known callee counts by its summary, which sees the `$drop` call
of the release. The one release the summary did not see, the assignment
of an element of a list of interface values, is fixed with this (#2082,
`POINTER-SAFETY.md` I9).

**When no view is taken**, each a fact of the source alone: the subject is
no local binding (the match reads a temporary of its own); the binding is
private (a local or a parameter by value that no closure writes and whose
address is not taken): reading the arm's binding after a statement that
names the subject is the every-build `E0377`. A function with a view is
not inlined (`has_type_view`): the inliner does not rename the pointer.

**Cost.** A release of an interface value: one relaxed load, as for an
enum. An arm with a view: two short critical sections of the pin lock.

**Not covered**, each filed:

- `if x is T` on such a variable narrows the variable itself: no arm, no
  binding and no view. Closed by not narrowing where other code can
  replace the variable: a global `var`, a `var` a closure captures, and
  every `var` parameter of interface type (E0348, #2022). The field-path
  form is #2080;
- a subject that is a parameter taken by value is a copy of the caller's
  bytes: a function value that replaces the caller's variable frees what
  the callee reads, match or no match (#2023);
- a closure that captures the binding of a type match arm does not
  compile (#1930);
- the variable of a `for` loop as the subject was not covered when this
  was written; its view is held at the element since #2192 (above).

Evidence at the time of the change: `tests/integration/type_match_view/`
(12 programs, each a shape the compiler before built into a read of freed
memory or of the wrong fields) run in the default, the release and the
debug build under valgrind with leak checking by
`type_match_view_memcheck.sh`, which also requires that
`type_match_view_private.iron` takes no view; the generated test's
`typeview` area (`prog_fuzz_borrow_typeview`, seeds of its own, run under
valgrind), whose programs check the numbers they read.

Evidence for the pointers (#2024): `tests/integration/type_match_view_pointer/`
(12 programs that stop at the read through a pointer that ended, each of
which read a wrong value or invalid memory before, and 3 that run), in the
default, release, debug and unoptimized builds under valgrind by the same
script; `test_runtime_match_hold` for the generation of a view; the
generated test's `typeptr` area (`prog_fuzz_borrow_typeptr`, seeds of its
own under valgrind), whose model says for each read whether it stops, and
which also draws a replacement made by a function the compiler knows.

### A `take()` of a local binding (#1473)

`x.take()` on a local binding of a type that is never copied implicitly
(`Iron_MethodCallExpr.moves_binding`, set by
`typecheck.c`) moves the value out and ends the binding. It runs no code
of the program and is not a call: `iron_borrow_callee_of` and the reach
walk skip it.

What keeps the moved place unread is `take_check.c`, which is not a
borrow rule and runs on every build: the flow of moved bindings (E0337),
and the places a `take()` may not be written (E0338: a binding a closure,
a task or a pointer shares, an expression that already read the binding,
a `for` loop over the binding or a part of it). A parameter, a field, an
element and a global that is not optional cannot be taken from, so no
summary has to say that a callee moved something out of its caller's
storage.

For the rules here a `take()` is a write of the whole place:

| Rule | What reads the take |
|---|---|
| Operands in use, and the match arm that views its subject (`borrow_operands.c`) | `builtin_changes` emits the binding as a changed place |
| B3 (`borrow_structural.c`) | `effect_visit` records a replaced place, `direct_change` reports it under a loop that holds it |
| B1 (`borrow_loans.c`) | `call_effect`: the result holds what the receiver held, with everything it borrows |
| The always-on view check (`view_check.c`) | a take of a binding with a live view of a list inside it is E0370 |

A `take()` that `typecheck.c` rejected is marked `take_rejected`: it moves
nothing, and no rule reads it as an unknown method.

Not done: `borrow_model.py` does not write `take()` of a local binding,
so the table above is held by fixed fixtures only
(`tests/compile_fail/take_*`, `tests/integration/v4/regressions/take_*`).

### A `take()` of an optional place is a call (#1473)

`p.take()` where `p` is a field, an element, a `var` parameter or a `var`
global of type `T?` (T never copied implicitly) leaves `null` in `p`. No
analysis learned a new kind of write for it. `check_value_take` in
`typecheck.c` rewrites the method call in place into a call of one of two generic
prelude functions (the last two of `src/stdlib/result.iron`, private to
the library; `OPT_TAKE_FUNC` and `OPT_TAKE_SOME` in `typecheck.c`), as
`rewrite_result_method` does for the methods of `Result`. Each takes the
place as a `var` parameter of type `T?` and assigns `null` to it; the
first returns the `T?` as it was, the second, used inside a null test,
the `T`.

The callee ident keeps `result_method == "take"` (the generic redirect
copies it to the instance's ident), which is how a pass tells this call
from one the program wrote. The place is an ordinary `var` argument
(`is_var_arg`), so the summaries, the operand rule, B1, B3, the thread
rule and the view check read a write of the place through a `var`
parameter, which they already understood. What had to be taught:

| Where | What |
|---|---|
| `typecheck.c`, `IRON_NODE_CALL` | the call ends the narrowing of its argument (by name and by path), and `narrowing_kill_assigned_in` counts it as an assignment in a loop body. A body is checked twice (generic bodies more often), so this is done at the rewritten call and not where the rewrite happens |
| `borrow_structural.c`, `direct_change` | the call is the statement's own write of the place, so the every-build rule for an element of the list a `for` loop is over (#1538) fires, as it does for `xs[i] = null`. A write by a callee the program wrote is still only seen with the checker on (#2136) |
| `view_check.c` | the diagnostic says "take() from" |
| `borrow_threads.c` | nothing for the take itself; the generator's `--takes` writing found that a `var` argument reached through a handle in a field was not a write there (#2168) |

The one primitive is the `take()` of the parameter in the two bodies:
`moves_place` on the method call, set only for that parameter name in a
standard library file. It lowers to `$take` on the parameter's slot (a
bitwise move with no copy and no drop) followed by `$take_check`, which
emits `IRON_TAKE_CHECK(place, size)`.

**Why a run-time stop.** An assignment to a place whose old value an
operation is still reading parks the old value until the operation ends
(the hold registry of `iron_heap_track.c`, #1522). A take cannot: the
value now has another owner, which frees it when it likes. So
`IRON_TAKE_CHECK` asks the registry whether an armed hold lies inside the
place (`iron_match_held_in`) and stops the program
(`iron_take_held_panic`, `take_in_use`) instead of letting the reader go
on with freed memory. With the checker on the same programs are E0377.

**A part that nothing keeps (#2320).** The same registry answers for the
parts of a lent interface value that the keep of #2032 cannot keep: an
object with a `drop` block, a lock, a channel, held by value. The
operation reads the key of its hold, a copy of the bytes, so replacing
such a part where the value lies ran its `drop` block under the reader.
Parking the part would change when a `drop` block runs, so the program
stops, as it does for a buffer that would be freed. `iron_lent_guard(key,
addr, size)` records the bytes the copy was made from (the place of a
`$match_hold` of an interface value; the element in the array of its
implementor for a held element of a list of interface values and for a
round of a `for` loop that copies the element by value). A guard counts
while the hold with its key is armed, ends with it (`iron_match_unhold`)
and follows the value where the holds do (`iron_match_moved_slow`,
`_shifted_slow`, `_reversed_slow`, and `IRON_LENT_GUARD_MOVED` where a
list of interface values moves an element inside an array). The stops:
`IRON_LENT_GUARD_CHECK` at the head of the drop glue of an object with a
`drop` block and of the destroy of a lock or a channel
(`iron_lent_guarded_panic`, `part_in_use`); `iron_match_moved_slow` when
bytes that are only a part of a guarded value are copied out to be
released (an element of an array of fixed size that is assigned);
`iron_match_held_in`, so `take()`, `pop()` and `remove()` stop with their
own panic. A variant kept behind a pointer is not copied when the
interface can hold such a part (`emit_iface_lent_takes`), is read where
it is and lies outside the guarded bytes. Fixtures:
`tests/integration/operand_kept/released_interface_*.iron`.

**The same for a value that is not an interface value (#2390).** An
object, a tuple, an optional, an enum or a fixed array lent by value is
read as the bytes the operation was given: kept with `$lent_pin` when it
owns something to retain or pin (#2027), not kept at all when it owns
nothing of the kind or holds a `nocopy` part (`hold_kind`). Neither keeps
a part whose release runs code, and no hold parks such a value. So
`note_operand` (hir_to_lir.c) lowers a guard of its own beside the keep,
or alone: `$lent_guard(place, key)` before the operation and
`$lent_unguard(key)` after it (`note_lent_guard`; a temporary of the
operation with `TempOwned.guard`). `place` is the read of the place the
operand names (the optional binding for a narrowed one, the element for
the variable of a `for` loop, each read again), `key` the slot of the
`$lent_pin` of the same operand or a `Bool` slot of its own. The emitter
writes `iron_lent_guard_object(&key, &place, sizeof(T))` and
`iron_lent_unguard(&key)`: a guard of the `whole` kind, in which any byte
counts, since the part may be all of the value (`read_res(h.r, f)`) and
replacing the whole value releases the part as well. The guard has no
hold, so it counts until it is taken back.

| Question | Answer |
|---|---|
| Which operands | Those `operand_needs_hold_for` keeps: `operand_lent_guarded` makes a value of kind `HOLD_NONE` go through the same questions (private place, later operands that run code, a function value beside it, what the callee changes) instead of leaving at once. Not the round of a `for` loop and not the subject of a match (`HIR_to_LIR_Ctx.no_lent_guard`), which are no operations. Not a value that is copied for the operation (`HOLD_COPY` that stays a copy): the operation reads the copy |
| Which types | `type_lent_unkept`: 2 when the bytes hold an object with a `drop` block (`IronLIR_Module.user_glue`), a `nocopy` object, a `Mutex`, `RWLock`, `Channel` or `FileHandle`; 1 when only an interface value in them may. The emitter decides the second kind with the implementors in hand (`emit_type_lent_unkept`): `settle_lent_guards` (`emit_settle_lent_holds`) takes out a guard with nothing to guard, with its ends, so the C of such a call is what it was. Parts behind a list, a table, a handle or a `Box` are not in the bytes |
| Which places | `lent_guard_place`: a place with one address (`operand_place_has_address`); what `get` lends from a list, as the element `xs[i]` read again where that only reads (`match_hold_place`); what `get_unchecked` lends, which is lowered to the element where it is; and the places of #2580, below |
| `Type.method(x)` | The receiver of a method that does not change it, written as the first argument, is noted as an operand of the call (`ufcs_static` in the lowering of a method call), as the receiver of `x.method()` is. Before, nothing was kept for it: a receiver that owns a list was read after the list was freed, and a temporary receiver was never dropped. Fixtures `released_lent_type_method`, `stopped_lent_type_method`, `kept_lent_type_method` |
| Handed out | `pop()` and `remove(i)` of a growable list ask `IRON_LENT_HANDOUT_CHECK` as those of a bounded vector do (`Iron_List_<T>_pop`, `_remove` in iron_runtime.h and emit_structs.c): the new owner would drop the element where no guard looks. `remove`, `insert` and `reverse` of a bounded vector take the guards along (`IRON_MATCH_SHIFTED`, `IRON_MATCH_REVERSED`) when the element holds such a part, not only when it holds a held place |
| When it is removed | `prune_iter_pins`, with the fact that removes `$hold_pin`: nothing between the guard and its end changes a place that is not the function's own (shared_change.h). A release of such a part is the drop of a value that is not a local's, a `drop` block, a `take()` or a list changed by the runtime, each of which that table counts |
| Other passes | `iter_pin_glue` names both calls, so the regions of other pins and holds read them as quiet; `func_summary.c` and `shared_change.c` count them as freeing and changing nothing; `lir_collect_receiver_loads` roots the place so that the load is not forwarded to a stored copy |
| Follows the value | As the guards of #2320: `iron_match_shifted_slow` (a list that grows, an element that shifts), `_moved_slow`, `_reversed_slow` |

Stops that are new for programs that ran: the two shapes #2027 and #2266
recorded as running (an object with a `drop` block and a String replaced
by the callee it was lent to, and by the function a list stage handed it
to) read the object after its `drop` block; they are now
`released_lent_drop_block_replaced` and `released_lent_stage_element`.
A value read where the caller keeps it (one that owns a list or holds a
`nocopy` part is passed by address) stops as well when such a part is
replaced: the callee would read the new part, and whatever it had read
out of the old one before. Fixtures:
`tests/integration/operand_kept/released_lent_*.iron`,
`kept_lent_guarded.iron`, and `*_guard_*` in `operand_kept_cost.iron`.

**The places the guard did not reach (#2580).** #2390 guards a place the
lowering can name with one address. Six ways of reaching a value had none,
and the operation read the part after its `drop` block had run; each is
now a place of `lent_guard_place` or of the emitter.

| Place | What it is now |
|---|---|
| A value bound with `heap` or in an arena | The binding is lowered to its handle (`fat_handle_value_source`), and `note_operand` kept nothing for it. The guard is taken with the handle as its place (`guard_at`): the emitter guards the cell the handle points at (`emit_lent_guard_type` gives the type of the object behind a handle or a pointer, `emit_receiver_addr` its address). An object in such a binding that is kept by what it owns or by a copy (`HOLD_LENT`, `HOLD_COPY`) is read through the handle, with its check, and those bytes are kept like any other operand (what #2419 did for an object that owns a `Box`): `h.absorb(h)` with a method that grows a list of the object read the buffer it had freed, and now stops at the pin (the 10 cells `heap` of `operand_beside_address/matrix.py`, fixture `stopped_lent_heap_binding`) |
| An element of a list laid out in columns, or a part of one | `settle_place_in_columns` took the guard out: the address of such an element is that of a copy of its row. A part of the element has an address, in its column (`emit_column_field_addr`), and the element is guarded member by member (`Iron_List_<T>_lent_guard`, as the round of a `for` loop is by `_guard`, #2382). The columns are one block that is freed when the list grows, and nothing moves a guard with a column, so the emitter pins the list for the operation where it is in columns at run time (`if (xs.soa) iron_list_iter_pin(xs.items)` before the guard, the unpin after `iron_lent_unguard`; `emit_lent_guard_columns`, `emit_lent_unguard_columns`, which finds the place by the key of the guard). A list in rows of the same object (every list of an object some list of the program lays out as `soa` has the generated type with columns) is guarded by the address of the element, as any list, and grows under the guard: it was not guarded at all |
| What `get` lends at a computed index | `argument_lent_place` (#2542) writes `xs.get(i)` as the element `xs[i]`, with the index evaluated once, for an element that lends (an interface value or a `nocopy` part). It now does so for an element with a part whose release runs code (`type_lent_unkept` is 2) as well, and for the receiver of a method of the program that is given its value (`by_value_receiver`) when the element is not lent where it lies. The receiver of a method that changes it, and a receiver with a `nocopy` part, are as they were (#1832) |
| The object behind a `shared` handle or a pointer, as the receiver | The receiver expression has the type of the handle, so nothing was asked about the object. For a method that does not change its receiver (`receiver_object_behind`, not `pointer_receiver_callee`, and not the `Box` case of #2419, which keeps the whole object) the object is an operand written as the read through the handle (`iron_hir_expr_deref`), `operand_needs_hold` is asked about it, and the guard is taken with the handle as its place. The key of the guard of a `shared` handle is a slot that holds the handle, and the emitter retains it there with the guard and releases it after `iron_lent_unguard`, so a guard that is settled or pruned takes the pair with it: the last release of a temporary handle, or of one the method replaced where it was read from, drops the object after the call, which is no release under the method (`kept_lent_guard_places`: `handle, replaced`, `handle, temporary`) |
| An element read through a view, a field read through a pointer a call returns | `place_behind_value`: the bytes lie at one address behind a value the operation evaluates once (the buffer the view is of, the pointee), so the read of the operand names the place and it is not read again. Not an element of a view of interface values |
| An element of a local list that a writable view changes | Not here: #2426 (PR #2895) made the place one the callee reaches when it is given the view or a function value that captured it, and the guard follows from that. Its cells are in the matrix (`local_under_view`, `local_object_under_view`) |

Two things a probing round found after the first version (2,241 programs
with both compilers). A method through a handle that is a field of an
element of a list in columns pinned the list, although the object behind
a handle lies in no list (`emit_lent_guard_columns` now answers no for a
place of a handle or pointer type). And `clear` of a list in rows whose
generated type may have columns ended a copy of each element
(`@_read` into a local), which no guard sees: it ends an element in rows
where it lies (`if (!_walk.soa) $_drop(&_walk.items[i])`), so clearing or
assigning the list under a call that was lent an element stops like a
list of any other type.

The pin of a list in columns stops more than the release of the part:
`pop`, `remove`, `insert` and growth of the list under the call stop the
program where a list in rows runs, as they have for an element with a
hold since #2310 (#2917: the guards would have to follow the values per
member).

Still open, each named in `held()` of the matrix: the receiver that is
`get` of an element with a `nocopy` part or a lock (#1832: the method
runs on a copy of the bytes), a part read through a `shared` handle a call
returns (#2579: `geth().r` is taken for a temporary and dropped), a
value whose part with a `drop` block owns a String (#2907: the call drops
a copy, in every place), and a receiver with a `nocopy` part or a lock
behind a handle that is an element of a list, which pins the list it was
read from (#2916: growing or clearing the list stops a correct program,
as before).

`tests/integration/lent_guard_places/matrix.py` writes the kinds of part
(an object with a `drop` block, a `nocopy` object, one with a `drop` block
that owns a list, a lock, a `drop` block in a value that owns a list) by
the places (32: the four #2390 guards and the ones above, each reached
the ways it can be) by the operation (argument, receiver, the part itself
as the argument) by the change a function value makes under the operation
(nothing, the part, the whole value, another value, the list grown past
its capacity, the list cleared, the list assigned, the handle replaced). Fixtures:
`lent_guard_places/released/{heap_binding,heap_binding_receiver,arena_binding,columns_element,columns_part,columns_receiver,rows_beside_columns,rows_beside_columns_cleared,get_computed,get_computed_receiver,shared_receiver,shared_receiver_element,pointer_receiver,pointer_call_field,view_element,view_parameter_element}`,
`operand_kept/stopped_lent_heap_binding`, `kept_lent_guard_places`, `kept_lent_handle_in_columns`.

**A `nocopy` object changed where it is (#2391, operator decision
of 2026-12-18).** The guard of #2320 stops a part that is replaced, dropped
or moved out. A part that is changed where it is by a method runs no `drop`
block and was not stopped: `use(l, func() { l.close() })`, with a `nocopy`
connection in the implementor of `l`, told the callee the connection was
usable after `close()` had run, because the callee reads the bytes of the
by-value parameter (a small implementor, and every element of a list of
interface values, whose copy is `_hb<key>_<tag>` for a large one).

The decision was option 3 of the issue (lend such a value where the
variable keeps it), with option 2 (stop the program) if the change reaches
beyond the emitter of such calls. It does. Keeping every implementor of
such an interface behind a pointer makes the callee read the one object
with no change to the call, and was written and measured (branch
`2391/layout-experiment`): the lowering takes a by-value interface
parameter, and an object that holds one, to be bytes of the callee's own
whose parts the caller's hold keeps from the key. With the cell shared,
the caller's hold pins the cell and keeps nothing in it, and the callee
lends a part onward without a hold. A probing pass of about 950 programs
found three kinds of read of freed memory that main does not have for a
small implementor (an object holding the interface value lent by value
and replaced; an interface value inside the implementor replaced while
the callee had lent it on; a counted part of the implementor lent on from
the binding of a type match), a stop that was lost for a part inside an
inner interface value, and programs that newly stopped at the pin of the
cell. Main has the first of these for a large implementor (#2576). So:

- `iron_lent_copy_guard(key, addr, size)` (`iron_heap_track.c`) records
  the bytes an operation reads a copy of, in the table of the guards of
  #2320 with a flag: such an entry does not answer for a release
  (`guards_hit` skips it), ends with the guards of its key, counts while
  the hold of its key is armed (a parked value is no longer at the
  address) and follows an element that moves (`iron_lent_guard_moved_slow`
  and the moves of the holds).
- Recorded at the hold of an interface place whose interface can hold
  a `nocopy` object by value (`emit_type_lent_single`: an object declared
  `nocopy`, a `Box` aside, itself or in a field, an array of fixed size,
  an optional or an object the type holds by value): the `data` of the value where it
  lies, which is the implementor it keeps inline. The bytes of the whole
  value are not used: an object with one field has the bytes of that
  field, and a method of the holder would be taken for a method of the
  value. At the hold of an element of a list of such values: the element
  in the array of its implementor, with the guard of #2320
  (`emit_lent_guard_element`, `copy`). Not for a round of a `for` loop,
  whose copy is made again when the method has ended (#2218).
- An interface that releases nothing has no hold (`iface_needs_glue`).
  When it can hold such a part (a `nocopy` object without a `drop` block:
  the program of the issue) the hold is written as the copy guard alone,
  and `$match_unhold` as `iron_lent_unguard(key)`;
  `emit_note_held_elements` records its elements.
- The check is at the head of the method, not at its calls:
  `IRON_LENT_CHANGE_CHECK(self, sizeof(*self))` in every method that
  changes its receiver (`is_mut_receiver_method`, not `readonly`, not an
  init, not a `drop` block) of an object type that is or holds such a
  part. It asks whether the receiver lies inside recorded bytes
  (`iron_lent_copy_holds`: inside, not merely sharing a byte, so the
  method of an object the value is a field of passes). Every way to the
  method comes through its head: the dispatcher of the interface, a `var`
  parameter, a method of the part called by a method of the implementor,
  the binding of a type match. Cost where nothing is recorded: one relaxed
  load.
- A large implementor in a variable or a field is lent where it is kept
  (`emit_iface_lent_takes`), nothing is recorded for it, and the callee
  sees the change. The two sizes still differ for such an interface: one
  stops, the other reads the object.
- The hold of the subject of a type match (`lower_lent_subject`, #2397)
  records nothing (`call.subject_hold`, set in `note_operand`): an arm
  that changes the subject where it is kept and does not read its binding
  again, `Tcp(t) -> { if t.usable() { self.close_at(i) } }`, is ordinary
  code, and the record cannot tell it from an arm that reads the binding
  afterwards. That arm reads the object as it was, which the checker
  reports for a local subject only (#2584).
- Not covered: a value that is wrapped at the call from an object of a
  concrete type, which no hold names (#2572). An element of a list of
  interface values bound to a `var` parameter and lent on from there is
  covered since #2585 (below). And one stop too many: an
  interface that releases nothing whose whole value is assigned under the
  call and then changed stops, although the callee reads its own copy,
  because nothing parks the value there and the record stays; the same
  when the lent holder or element is removed and its neighbour, now at
  the address, is changed (#2577). A
  field cannot be assigned through the binding of a type match (E0234), so
  a method is the only way to change the object where it is.

- Only an object declared `nocopy` is one of a kind in this sense. A lock,
  a channel, a file and an object with a `drop` block that is not
  `nocopy` are read as they were at the call, as #2328 states for the
  variable of a `for` loop (`for_round_iface_handed/reads_drop_*`,
  `reads_lock_*`): what the method releases is kept or stopped by the
  guard of #2320, and the stop of #2391 is not asked for them.
- The stop comes before the stops of #2320 and #2328 for a `nocopy`
  implementor, since the method that would release the part is stopped
  at its head (`released_interface_nocopy_part`, `released_interface_take`,
  `for_round_iface_handed/stops_nocopy_*`). It also stops a method that
  changes only a plain part beside the `nocopy` object
  (`changed_interface_nocopy_beside_array`, `_beside_vector`): the price
  of option 2 that the issue names.

- A later operand of the same call is under the hold: `show(l, l.step())`
  gave `show` the bytes as they were before `step()` ran, and stops at
  `step()` (`changed_interface_nocopy_later_argument`).

Fixtures: `tests/integration/operand_kept/changed_*.iron` (11, each stops
after "before", in four builds) and
`kept_interface_nocopy_changed_elsewhere` and
`kept_interface_nocopy_match_subject` for what goes on running.

**A place given as a descriptor (#2585).** A `var` parameter of interface
type is a pointer, and the caller does not always point it at an interface
value. For an element of a list of interface values, which keeps each
implementor in an array of its own, it points at the list and the position
(`.tag = IRON_IFACE_ROW`, `IronIfaceRow`); for an object of a concrete
type (`var t = Tcp(1)`, a field, an element of a `[Tcp]`) at a value whose
`data` is the address of that object (`IRON_IFACE_REF | tag`). Methods and
the assignment of the parameter read the descriptor (`<I>_ref_<T>`,
`<I>_store_ref`), and a read by value does (`<I>_read_ref`). Four kinds of
code took the bytes behind the pointer for the value:

- the hold of the parameter lent on by value (`use(l, ...)` in
  `f(var l: Link)`): the key took the descriptor, `<I>_lent_pin` found no
  implementor under that tag and kept nothing, and the guards recorded the
  descriptor. The callee read a String after a method had replaced it (6
  invalid reads for the program of #2587; the same without `nocopy`), and
  an object declared `nocopy` as it was (the issue);
- a lambda that captured the parameter and read it (`*_e->l`): a type
  match tested the tag of the descriptor and took the wrong arm, and
  `kind(l)` was given the descriptor;
- a lambda that assigned it (`*_e->l = value`): the descriptor was
  overwritten, the place kept its value and the new one leaked;
- the release before an assignment (`<I>_drop(l)`): nothing is released
  under the tag of a descriptor, and `<I>_store_ref` copies the new object
  over the old one of a concrete type, which leaked.

`emit_place_may_be_iface_ref` (emit_helpers.c) says which places can be a
descriptor: the slot of a parameter given by reference (also the view of a
type match arm) and a variable a lambda captured by reference, of
interface type. Whether one is, is known when the code runs (the same
function is called with a variable and with an element), so each site
tests the tag:

- **The hold** (`$match_hold`, emit_c.c). The key is declared with
  `_hd<key>`, which the hold sets. For a descriptor the key is given
  `<I>_lent_ref_value(p)`: the bytes of an implementor the value keeps
  inline, the address of one it keeps behind a pointer; `<I>_lent_take`
  then keeps what the value owns from the key and gives a large
  implementor a cell of its own, so the key is the value as it was when
  the hold started and nothing in it is the caller's. The hold is on
  `<I>_lent_ref_place(p)`: the entry of the element in the order of its
  list, where `Iron_SplitList_<I>_set` parks the value it replaces (the
  parking text is written for an interface with such a hold,
  `note_held_ref` in emit_split.c), or the descriptor itself for an object
  of a concrete type, which nothing parks. `<I>_lent_ref_guard(key, p)`
  writes the guards on the implementor where the place keeps it: that of
  #2320 for one with a part the keep does not keep, and the record of
  #2391 and #2384 for one that is or holds an object declared `nocopy`, a
  list, a map, a set or a `Box`. The end of the hold lets the key go with
  `<I>_lent_untake` when `_hd<key>` is set. Where the place is a value the
  code is what it was.
- The operation is given the key: `emit_settle_lent_holds` leaves the
  yield of such a hold in place for every interface with glue. The read
  of the parameter that only names the place of such holds is not
  written (`emit_load_only_names_held_ref`): `<I>_read_ref` copies a
  large implementor into a cell nothing frees (#2051), which would be
  lost on every call.
- An interface that releases nothing has no hold; where it can hold an
  object declared `nocopy` the copy guard alone is written, and for a
  descriptor it is `<I>_lent_ref_guard`.
- **A lambda** reads the captured parameter with `<I>_read_ref` and
  assigns it with `<I>_store_ref`, as the parameter's own function does.
- **The release before an assignment** is `<I>_drop_ref`: the object of a
  concrete type is released where it lies (`<T>_drop`, as the assignment
  of that variable does), an element given by its position is released by
  the assignment itself, and a value is released as before.

What an assignment under the call does: of an element (by its name or
through the parameter), the old value is parked and the callee goes on
reading it; of an object of a concrete type, the object is released where
it is, and the callee reads the key (a part with a `drop` block there
stops with the guard of #2320, a list the keep has pinned with the pin).

Tests: `tests/integration/var_iface_ref/matrix.py` (833 programs:
implementor by place by way by change; 404 fail with the compiler before
the change: 130 memory errors, 84 leaks, 190 wrong reads),
`operand_kept/changed_interface_nocopy_var_row`, `_var_row_owning`,
`_var_concrete`,
`changed_interface_list_var_row.iron`, `kept_interface_var_ref_lent` and
`kept_interface_var_ref_lambda`.

**A write inside a list of a lent interface value (#2384, operator
decision of 2026-12-22).** The same copy of the bytes has a second way to
go wrong. A list, a map, a set and a `Box` the value owns are not copied
for the call (a list is never copied implicitly): they are pinned, and the
pin stops what would move or free the buffer. A write that leaves the
buffer where it is went on, so after `g.grow()` under `f(g)`, where `grow`
adds 100 to a number and assigns `rows[0]`, the callee read the number as
it was and the row as it is now: `73` for a value that was `6` and is
`173`. The decision is the stop, with the guard of #2391.

- **What is recorded.** `iron_lent_copy_guard` at the hold of the place,
  for an interface one of whose implementors is or holds by value a list,
  a map, a set or a `Box` (`emit_type_lent_listed`; an interface whose
  values cross a library boundary counts): the implementor where the value
  keeps it inline, the element in the array of its implementor for a list
  of interface values (`emit_lent_guard_element`), and the cell of a large
  implementor where the hold copies it for the call
  (`<Iface>_lent_cells`, written before `_lent_take`). The record is the
  one of #2391: it ends with the guards of its key and counts while the
  hold is armed, so a value assigned whole under the call (parked) is not
  watched any more.
- **Who asks.** A method that changes its receiver, of an object type
  that is an implementor of an interface or is held by value by one
  (`emit_type_lent_change_listed`) and is or holds such a part. Not at its
  head: before each statement that may write inside such a part
  (`emit_fn_change_sites`, `IRON_LENT_LIST_CHANGE_AT`). The released
  manual says a method that changes the value under the call is read as it
  was (#2088), and the fixtures of #2032 change a String, an enum, a
  handle beside a list: asking at the head stopped them, and stopped a
  method on a path that writes nothing (`grow(0)`). `emit_fn_change_sites`
  says "no" only for uses of the receiver it knows to be harmless (the
  list is in its comment): reads, stores into the method's own variables,
  assignments of fields of the receiver and of objects it holds by value
  (what is replaced is kept for the call or stopped by the pin, #2032),
  elements of an array of fixed size or a bounded vector on that path,
  `$drop` of what is replaced, a method of a list, a map or a set that
  only reads it (`emit_name_reads_collection`), a method of an object on
  the path that holds such a part (which asks for
  itself: its receiver lies in the recorded bytes), a method of an
  interface value on the path whose implementors with such a part all lie
  in its bytes, a readonly method of an interface value (every
  implementor's is looked at, `emit_iface_method_writes`; also for a
  value given by value to a method of another interface value), the
  method's own pins and holds, a type test, a stage over a list of
  values that share nothing, a number of an optional part once a null
  test narrowed it (the optional lies in the bytes of its owner), and a
  call given a part on the path that owns no such collection and holds
  no pointer. Every other use of a value derived from the receiver is a
  statement that asks, and so is a call that gives a number read from a
  list of the receiver to a `var` parameter (the number is written back
  where the list keeps it).
  A value given **by value** to a function of the program, or the
  receiver of a readonly method, cannot be assigned there, but it is not
  harmless as it stands: `unwrap()` of a `Box` in it and `Ptr.of` hand
  out a pointer that can be written through, or the value is such a
  pointer. So the callee is scanned the same way with that parameter as
  the root (`emit_param_writes`), and the call asks when the scan finds
  a write, a store into a global, or anything it does not know. The
  answer is kept per function and parameter. A function that is being
  scanned (it calls itself, or two call each other) is taken to write
  nothing, since it writes only where one of its statements does and
  those are seen by the scan that is running; what was concluded on that
  assumption is kept only if the outermost scan finds no write (then the
  assumption held for every function on the way), and dropped
  otherwise.
  A derived value whose type shares nothing with what it was read from
  (`emit_type_shares_nothing`: a number, a `String`, an enum, an
  optional, an array of fixed size or an object made of those) is two
  things: a place when it is written through (`self.pts[0].a = 70`
  writes inside the list) and a plain copy when it is given away
  (`self.pt = self.pts[0]`, `val l = [self.pt]`, a by-value argument),
  which is no use of the receiver. The result of `copy()` is not derived
  for a list, a map or a set of numbers, Bools, Strings or lists of them
  (one of objects or pointers is: a pointer in it names the same cell).
  A statement that is not written out as one in C (a block nothing
  reaches, an expression kind this does not name) makes the method ask
  at its head.
  The method asks once, at its head, whether its receiver lies in
  recorded bytes (`IRON_LENT_HIT`), and each statement tests the answer:
  what is lent while one of its own statements runs was lent when it was
  entered, because a call that was lent the value later has returned
  before the method goes on, and the value is not assigned whole while a
  method runs on it (the pin of the receiver). So a loop that assigns
  elements tests a local `bool`. Two kinds of method ask anew at each
  statement instead: one that awaits or spawns, and one that lends
  something itself (any `$` hold: `with_number(g, poke(self))` in a
  method of `g` starts the lend after the head was passed; found by the
  probing pass, cells `selflend_*` of the matrix). Where such a method
  would ask at its head, its head and every statement of it ask. The
  answer of the head is that of one task: a second task that starts to
  read the value between the head and the write is not seen, and asking
  at the write would only narrow that window. Such a program is a race
  that the thread rule accepts today (#2445).
- **Why the method and not the store.** The table of the issue has writes
  of a number into a list of numbers. A check at every element store of
  every program is what option B of the issue costs; the fields of an
  implementor are reached through its methods when the value is in a
  place of the interface type (the binding of a type match is not
  assignable), so the methods are where such a write goes through. One
  way round them is left, found by the fifth probing pass: a field of a
  receiver or a local that `is` narrowed to the implementor is assigned
  by name (`if self.shape is Circle { self.shape.xs[0] = 70 }` in a method
  of the object that holds the value; a narrowed local given to a `var`
  parameter of the implementor's type). A global is not narrowed (E0348).
  It is listed below.
- **What it does not reach**, each a cell of the matrix that is held to
  the mix it reads today (`GAPS`, `gap_<name>_issue_<n>`), on the issue
  that holds it: a plain object lent by value, whose fields are assigned
  by name; a reference into the list that was handed out before the value
  was lent (a method gives its list to a function with a `var` parameter,
  which lends the owner and writes through a lambda); a value lent from a
  copy of where it is kept, which shares the list (a field of a readonly
  receiver, of a by-value parameter, an element of an array given by
  value, a stage over an array), a function value that captured the
  pointer `unwrap()` gave before the value was lent, a readonly method
  that writes the cell of a `Box` and is called directly on the lent
  value (it is given its receiver by value and has no address to ask
  about), a place narrowed by `is` that is written by name outside the
  implementor's methods (#2876); the variable of a loop over an
  array of fixed size or a bounded vector (#2398); what `Map.get` hands
  out (#1832); a concrete object converted at the call (#2572). Some
  statements ask where they need not (#2878): a part that holds a list
  given to a `var` parameter of a function that only replaces a number
  in it, a copy of an object that owns a list which a reader returned
  and the method then changes (`get` on a list of lists does share the
  inner list, #1982), a method of an interface value in the receiver
  whose list-owning implementor is large, a list a stage, a slice,
  `keys()` or `values()` made that is then changed, a stage that reads
  over a list of lists or of objects that own one, a number, an enum or a
  tuple that is optional or a field of the receiver given to a `var`
  parameter, `push` on a bounded vector of parts that own a list, a
  read-only view of a list of the receiver.
- **The gate.** `tests/integration/lent_list_changed/matrix.py`
  (`test_lent_list_changed_matrix` runs one program in thirteen of the
  first group and all of the others): size of the implementor by what it
  owns by where the value is kept by the route of the change by the
  change (2,808 programs); the ways a method reaches the write or only
  reads, for a global and an element of a list (`WAYS`, 188); a method
  that starts the lend itself (`SELF_LENDS`, 10); the known gaps (15).
  Each prints a direct read before the call and what the callee read: 622
  must stop with the message, 54 stop at the pin of a `Box` as before,
  2,330 run and the callee reads what the direct read gave, 15 are held
  to the other value they read today (3,021 programs). With main's compiler 432 of the 540
  must-stop programs of the first group read a mix. Run the whole matrix
  after a change to the hold of an interface value, to
  `emit_fn_change_scan` or to the record. The generator knows the stop
  too (`prog_fuzz_borrow_ifaceowned`: a method that grows a list, a map
  or a set of the value, or writes an element, under a call that reads a
  copy).
  `operand_kept/changed_interface_list_*` (15) and
  `kept_interface_list_contents` run in four builds under valgrind in
  `test_borrow_operands_memcheck`.


**The element of a round (#2382).** The variable of a `for` loop is the
bytes of the element, and the keep of the round (`keep_for_round`)
retains and pins what the element owns. An object with a `drop` block
that is the element, or lies in its bytes, has one owner: replaced by
code the round runs, its block ran under the round (and a `nocopy`
element, which has no keep, was read after it was freed). So the keep
has a guard as well: `$round_guard(element, slot)`, written as
`iron_lent_guard_round(key, addr, size)` on the element where the list or
the view keeps it (`Iron_List_<T>_guard` for a list that may be kept in
columns: member by member, and `_moved` takes the guards to the copy an
assignment releases the element from), ended by `$round_unguard`
(`IRON_LENT_UNGUARD`). Both carry the number of the keep, so the guard
is taken out with it (`iron_lir_prune_round_keeps`) and ends where it
ends (`iron_lir_settle_round_ends`); an element with such a part and no
other keep has a keep of the guard alone. Which elements: those with an
object that has a `drop` block in their own bytes (`round_drop_part`
where the loop is lowered, which counts every interface value;
`emit_type_drop_part` where the code is written, which knows the
implementors and writes nothing when none has one). Not an element that
is held by its place: what is released there is parked for the round.
A guard of a round counts only where a `drop` block would run: the
checks at the drop glue of an object with a `drop` block, and at an
assigned element, `take()`, `pop()` and `remove()` of a type with such
an object in it, ask `iron_lent_guarded_in`; the checks at the destroy
of a lock or a channel, and at those sites for a type without such an
object, ask `iron_lent_guarded_part`, which leaves the guards of rounds
out (the round keeps a lock by a count once #2381 is closed, and an
object without a `drop` block by what it owns). The panic is
`iron_lent_guarded_panic` with its own text (`element_in_use`).
An enum or an interface value in the element that is replaced while a
match arm or an operation holds its place would be parked for that hold
(`iron_match_park`, in its release glue) and its `drop` block would run
when the hold ends, under the round and past every check above. The
release glue of an enum or an interface with such an object in it asks
the guards of rounds first (`IRON_LENT_ROUND_CHECK`,
`iron_lent_guarded_round`: those alone, so what is parked for an
operation outside a guarded element is as it was). This stops a round
whose guard is still there when the value is replaced, also when the
hold would have ended after the guard: a round whose last read of the
variable is the match or the call itself (#2626). The guard that follows
the parked value (#2398) is the exact form.
A round that holds the places of the enums and interface values in its
element (`$parts_hold`, `iron_match_hold_round`, #2326) parks what is
released there until its keep ends, so nothing of it is dropped under
that round. Its guard is made with the slot of its keep
(`iron_lent_guard_round_held`; `$round_guard` has the slot as a third
operand), in which the keys of its holds lie, and does not count for an
enum or an interface value released at a place the round itself holds
(`guard_round_holds`: the checks `IRON_LENT_HELD_CHECK` at an assigned
element of such a type and `IRON_LENT_ROUND_CHECK` in the release glue).
The hold of another round on the same place says nothing: a loop over a
view holds nothing, a loop over the list inside it holds the place, and
its round ends first; the guard of the outer round stops the
replacement (`borrow_for_element_drops/element_view_over_held_round.iron`
read freed memory before). A guard that lies in the value parked there
ends with the park (`match_park`): it had followed the value to the copy
it was released from, a slot of the stack, and would stop whatever came
to use that slot. Two more things such a round lets go. What is released
inside a place whose value it has parked (the hold keeps the place it
was taken at and the size of the value, `home` and `psize`): that is a
later value, which the round did not read when it started, so a field
given a second value in one round is released at once, as on a round
without a guard. And a value whose objects with a `drop` block all lie
in enums and interface values (`emit_type_drop_part_unheld` is false:
the whole element of such a type, an optional enum), released by an
assignment: `IRON_LENT_HELD_PARTS_CHECK` leaves out the guards made with
a slot, each part is parked for the round when the release glue comes to
it, and a guard that lies in the bytes released ends at the check, when
nothing else stops the release. The slot is given to the guard only
where `$parts_hold` of the same slot is written in the function.
`pop()` and `remove(i)` of a list ask the guards of rounds as well
(`IRON_LENT_HANDOUT_CHECK` of #2390): the pin of a loop over the list stops
them, a loop over a view has no pin, and the element went to an owner
that dropped it under the round
(`borrow_for_element_drops/element_view_pop.iron`, `element_view_remove.iron`).
Stops the rule still makes where no `drop` block would run under a
reading round: #2659.
Fixtures: `tests/integration/borrow_for_element_drops/*.iron`,
`borrow_accept/for_round_drop_parts.iron`,
`borrow_accept/for_round_parked_*.iron`,
`match_held/for_round_parked_under_call.iron`, the kinds `tagged`, `res`,
`holds` and `optres` of `tests/integration/for_round/matrix.py`. A loop
over an array of fixed size or a bounded vector has no keep of a round
(the loop's copy owns what it copied, #2136) and its own guard, next
paragraph. Not covered: an object with a `drop` block
and no field, which has no bytes to guard (#2629).
An end of the keep is offered before the first statement of the round
as well (it was offered only after one): a round that never reads its
variable would otherwise be stopped by the guard, as one whose element
owns a list was by the pin, for a variable nothing reads.

**The elements of a loop over an array (#2398).** A loop over an array
of fixed size or a bounded vector reads every element out of a copy of
the array (`iterable_val` is a load of the whole `Iron_BVec_<T>_<N>`).
Since #2136 that copy owns the strings, handles, lists and cells it
copied ("The copy a loop over an array owns"), but an object with a
`drop` block has one owner, the array, and its block runs when the
element is replaced there. So what #2382 says of the element of a round
holds there for every element the loop has not read yet: the first round
can release the object the last one reads. The guard is taken beside the
copy or the pins of #2136, on the array where it lies, and stops the
replacement before the pins of the loop are asked. The guard has two parts, lowered
by `loop_guard_start` and `loop_guard_round` in `hir_to_lir.c`:

- `$loop_guard(array, span)` where the loop took its copy:
  `iron_lent_guard_span(span, data, size, len)`, one entry of the guard
  table for all the elements the copy has (`count` elements of `size`
  bytes, the first with the index `first`), a guard of a round in every
  other respect. `span` is a slot of the loop. Ended on every way out of
  the loop by `$loop_unguard(span)`.
- `$loop_guard_take(key)` and `$loop_guard_skip(span, index, key)` at the
  start of each round: `IRON_LENT_GUARD_SPAN_NEXT` takes the element of
  the round out of the entry of the loop and guards it under `key`, a
  slot of the round, until `$loop_unguard(key)`. The take is the start of
  a keep of the round like any other: `iron_lir_settle_round_ends` puts
  its end after the last read of the variable, and
  `iron_lir_prune_round_keeps` takes it out where nothing between the two
  may change a place that is not a local. The skip is no part of that
  keep; without it the skip loses its third operand and the element
  simply leaves the guard of the loop (`NULL` for the key). The guard of
  the loop is a keep as well, from the pre-header to the ways out, and
  goes with its skips where the whole loop runs nothing of the kind: such
  a loop compiles to the code it compiled to before.

So an element is guarded from the start of the loop until its own round
has read its variable for the last time. A task the round starts that
reads the variable (a `nocopy` value is captured by its address) reads it
for as long as it runs, which no instruction of the function shows: the
keep of such a round lasts for the round, as for every round with a task
that reads its variable (`iron_lir_settle_round_ends`, #2388;
`loop_fixed_task_borrows_variable.iron`). The entry is by address, and the
elements can move while the loop reads its copy: before anything that
moves values (`iron_match_moved_slow`, `_shifted_slow`, `_reversed_slow`,
`iron_lent_guard_moved_slow`) an entry of several elements that shares a
byte with them becomes one entry for each (`guards_single`), which the
moves then follow as they follow any guard, and the round finds its
element by the index it had in the copy. `insert` and `remove` on a
bounded vector shift the guards whenever the element type has such a part
(they did only for a type that can be a held place). The growable lists
the array is read out of (`for r in self.xs[0].rs`) are pinned for the
loop with the pin under which a list grows (`iron_list_grow_pin`, #2310;
`loop_guard_lists`): the buffer may move and other elements may be
inserted and removed, with the guards following; handing out the element
the array lies in stops with the panic of `remove()` or `pop()`
(`IRON_LENT_ROUND_HANDOUT_CHECK`), and
clearing, sorting or freeing the list stops as under that pin. A computed
index on the way to the array is evaluated once (`match_subject_index_once`),
so that the lists can be read a second time. No guard is taken, and the
loop is as before, when a list on the way cannot be named again (a list a
call hands out, #2597; a path of more than 32 steps, `LOOP_GUARD_LISTS`), over a temporary, over a part of a `val` of
the function that nothing else reaches, and over an array in the bytes of
a parameter taken by value that is not lent by address (`value_params`,
`loop_guard_wanted`): those bytes are the function's own copy for the
call, nothing assigns to them, and what the caller's place owns during
the call is the call's to keep (where the call keeps nothing, an argument
that holds an interface value with a `nocopy` implementor, the parameter
reads what was released with or without a loop: #2431; `shape_fuzz` seeds 13 and 36 wrote this
loop with a function value in its body;
`borrow_accept/for_loop_guard_value_parameter.iron`). A build fails
(`#error`) rather than write a guard without the address of its array:
the array of a parameter lent by address (it holds a `nocopy` object) is
guarded where the caller keeps the object (`emit_lent_param_part`), and
that of an element `get()` hands out where the list keeps it
(`match_hold_place`).

A list stage (`forEach`, `map`, `filter`, `reduce`) over such an array
needs no guard of this kind: the array is lent to the stage by value and
guarded where it lies for the whole call (#2390), so a function of the
stage that releases an object with a `drop` block in any element stops
the program there.

The guards of such a loop are guards of rounds, so every check of #2382
counts for them as it is: an assignment to an element, `take()`, `pop()`
and `remove()` stop by the type of the element (#2599), the drop glue of
an object with a `drop` block stops where it runs, and an enum or an
interface value with such an object in it that is released in a guarded
element stops before it is parked for a match arm or an operation that
holds its place (`IRON_LENT_ROUND_CHECK`).

Where the loop also holds the places of the interface values and enums
in its elements (`LOOP_COPY_HOLDS`, #2728: the keys of those holds are
the same parts in the loop's copy), the guard carries the slot of the
copy: `$loop_guard(array, span, copy)` is
`iron_lent_guard_span_held(span, data, size, len, &copy, sizeof copy)`,
and the guard of each round taken out of it keeps the slot. It is then
what the guard of a round over a list that holds its element is
(`iron_lent_guard_round_held`): a value released at a place the loop
holds is parked for the loop and is not stopped, a value at a place
whose value was parked is another value, and a value whose objects with
a `drop` block all lie in held parts ends the guard of the element it is
released from (before that, an entry of several elements that shares a
byte with it is split, `guards_single`). So an element that is replaced
whole, or whose interface value is, goes on being read as it was, as it
did without the guard; an object with a `drop` block that lies at no
held place (a field of an implementor that lies in the interface value,
replaced by a method) still stops the program. The slot is given only
where `$loop_pin` writes the holds (the array is read from storage the
function can name, `emit_vid_is_storage_path`); where the keep of the
copy is taken out the guard loses its third operand
(`iron_lir_prune_round_keeps`), and the guard does not keep the copy.
Where the loop holds no place, the check above stops a round whose last
read of its variable is the match or the call itself, as it does for a
loop over a list that does not hold the place (#2626): the guard that
goes with the parked value and stops only where the block would run
under a reading round is kept on the branch `2398/exact-parked-guards`,
written for the form #2382 had before the rounds held places, and is the
follow-up there.
Fixtures: `borrow_for_element_drops/loop_*.iron`,
`borrow_accept/for_loop_guard_near_misses.iron`,
`compile_fail/borrow/for_element_by_fixed_parked_*.iron` (what the loop's
holds park: rejected where the checker runs, clean in a default build),
the containers `fixed` and `bounded` of
`tests/integration/for_round/matrix.py`,
`borrow_accept/thread_loop_guards.iron`, `test_span_guard_*` in
`tests/unit/test_runtime_match_hold.c`, the kind `dropped` of
`tests/integration/for_round/array_matrix.py` and the kinds `res` and
`node` of `array_pins_matrix.py` (an object with a `drop` block around an
enum the loop holds; 658, 171 and 213 programs: the element or the whole
array replaced, a bounded vector emptied or popped stop in every place
but an array taken by value; a part without a `drop` block replaced, a
push, a finished element replaced run). What else an element of such an
array owns is kept by the loop's copy and its holds (#2136).

**The gate** (`tests/integration/take_place`, `test_take_place_gate`):
each case is one program written three ways, `P.take()`, `P = null` and
`wipe(P)` for a `func wipe(var p: T?)` the program declares. The three
must get the same verdict (codes and lines) in default, on and strict, and
the accepted ones the same output under valgrind with no error.
`differences.txt` lists the cases where they do not, each with its reason;
an unlisted difference and a listed one that no longer occurs both fail.
The thread generator's `--takes` writing does the same for the thread
rule: every direct write of the shared object is a take of an optional
field, against the same model verdict.
`scripts/thread_calibration.py OLD_IRONC NEW_IRONC OUTDIR` runs every
writing of the generator over seeds 1 to 6000 with two compilers and names
each seed they answer differently: the calibration a change to the thread
rule states in its pull request.

### `try` is an exit in the middle of an expression (#2037)

`try e` is an `Iron_UnaryExpr` whose `op` is `IRON_TOK_TRY`: every walk
visits its operand as it does the operand of `-`. What is new is that the
function may return where the `try` stands, after the operand ran and
before anything to its right does.

| Analysis | What reads the `try` |
|---|---|
| The flow engine (`borrow_flow.c`, `flow_expr`) | the state after the operand is duplicated, unwound to the base of the function with `IRON_FLOW_EXIT_RETURN` and joined into the function's return state; the walk goes on with the other copy. Not inside a `defer` body, where a `try` is already E0344 |
| Liveness (`borrow_flow.c`, `live_node`) | a statement whose own expressions hold a `try` has the exits of every open block live before it and in the set recorded after it: what a deferred statement or a drop reads is live at the `try`, as at a `return` |
| Moves (`take_check.c`), awaits (`concurrency.c`), surely-awaited tasks (`capture.c`) | each runs its deferred work on a copy of its state at the `try` and counts the `try` as an exit; these run on every build |
| B1 (`borrow_loans.c`) | nothing follows a borrow from the `Result` into the value yet. A `try` on a `Result` whose type can hold one (a pointer, a view, a function value, an interface value, a type parameter, through enums and objects) is reported (E0376) instead of being read as a value without loans |
| The guard-setter summary (`borrow_summary.c`) | a `try` before the last statement is a way out, like a `return` |
| Fix suggestions (`borrow_fix.c`) | a statement with a `try` is not moved |

The shape matchers that look for one exact statement (`borrow_threads.c`,
`borrow_consume.c`, `borrow_callorder.c`) do not match through a `try`,
which is the conservative answer.

Not done: the reference models and the generators do not write `try`, so
the table above is held by fixed fixtures only
(`tests/compile_fail/borrow/try_*`,
`tests/integration/borrow_accept/try_with_live_borrow.iron`). Following a
borrow through `try`, so that the E0376 stop goes away, is open.

### An element changed under the loop that reads it (#1538)

The variable of `for s in xs` is the bytes of the element, copied without
a retain: a String's pointer, an object's fields with the headers of the
lists stored in them. The pin of the loop keeps the buffer of `xs` in
place and nothing else. So `xs[0] = name(9)` releases what `s` points to,
and `gs[0].list.push(x)` moves a buffer whose header `g` copied. Both
passed every rule: B3 took a `for` hold to be hit by a change of the list
only. Measured on main with valgrind: an invalid read for a String, an
object, an optional, an enum payload, an interface value, a `shared`
handle, a closure, a list or a map inside the element, `+=` on a String
field, `set`, and for a fixed array and a bounded vector, which a loop
copies no better.

The owner's decision (2026-12-14) is to reject the write, with no retain
or copy per iteration. The rule, in `borrow_structural.c`:

- **What counts.** While a `for` hold on `L` is live, a change of a place
  that lies in an element of `L` (`L[..]` is a prefix of it,
  `element_change`) when it is one of: the element or a part of it given
  another value, and the old value owns memory (`Effect.owned`, from
  `gives_back` on the type assigned); a list, map or set stored in place
  in the element that grows, shrinks or is replaced (`Effect.inside`
  for `put`/`add`, the old list effects otherwise). "Stored in place"
  means no further growable list lies between: `Place.stored` counts the
  steps up to the last element of a growable list, and a change behind a
  second one (`for g in gs { gs[0].rows[1].name = n }`) is no hit, since
  `g` copied the header of `rows` and the loop reads nothing behind it
  without an index of its own. Fixed arrays are stored in place and do
  count. A write of a number, a Bool or a plain enum is no hit.
- **A fixed array or a bounded vector.** A loop over one whose elements
  own memory starts a hold too (`Hold.fixed`), hit by the same element
  changes, by the replacement of the array, by a bounded vector that
  loses elements (`pop`, `remove`, `clear`: `loses_owned`) and by a list
  on the way to it that loses the element it is in. Adding to a bounded
  vector moves nothing and is no hit. The loop may be a callee's: a
  function that runs a function it is given inside its loop over such an
  array (a global, a field of its receiver, a view it is given, a view of
  a global) gives its caller the same hold as for a list, with `fixed`
  set (`loop_site`, `self_loop_fixed`, `global_loop_of`,
  `view_arg_hold`; #2261, `for_element_by_*_global_loop*`,
  `for_element_by_*_method_loop*`, `for_element_by_view_fixed_*`, near
  misses in `borrow_accept/for_fixed_callee_loop_near_misses.iron`).
  An optional one is the same array (#2756): the callee names it under
  the check that narrows it (`if o != null { for s in o { f() } }`), but
  the argument its caller gives for the `var` parameter, and the same
  parameter handed on by a function between the two, is named before any
  check and has the optional type. `is_owning_fixed` looks through the
  optional, as `is_growable_list` and `is_table` always did; without that
  `arg_loop_hold` made no hold for the argument and `loop_site` no entry
  for the relay, and `each(go, chgn)` was accepted where the same program
  without the `?` was E0377 (`for_element_by_optional_array_param_*`,
  ten; near misses in
  `borrow_accept/for_optional_array_param_near_misses.iron`). A loop over
  an optional array under the receiver or under a parameter was held
  already, since the place the callee names there is the narrowed one.
- **An index is not compared**, as everywhere in B3: `xs[1] = v` in the
  iteration that reads `xs[0]` is rejected.
- **Where it is an error.** A statement of the body of the loop itself
  (`own_body` in `changed`: the hold is a `for`, of this function, at
  this lambda depth) is E0377 on every build, since the checker is off
  by default and the program is wrong in every mode. `--no-borrow-check`
  waives it as it waives the rest. A change made by what the body calls
  (a function, a method, a lambda written at the call or bound to a
  `val`, a `drop` or `copy` block, a callee's loop over the caller's
  list, the two names of #1765) is found from the Effects and is
  reported where the checker is on: `//iron:borrow`, `on`, `strict`.
- **Effects.** `effect_visit` records an assignment of an owning value
  into a place with an element step, or behind a `var` parameter, `self`
  or a handle, as an Effect with `inside` set, which only `element_change`
  reads: the old checks skip it, so no verdict of the rules before it
  moves. Globals without an element step are not recorded (nothing
  iterates a part of them that is not a list change already).

E0346 (a local list changed in its own loop, in the type checker) is
unchanged and answers first for `push` and friends.

What the rule rejects in the repository, counted over every `.iron` file
with main's compiler and this one: in a default build one file,
`tests/integration/v4/regressions/for_iface_list_element_grows_array.iron`,
whose loop body assigned the element (it was in `elide_parity_known.txt`
for that reason, and is converted: the write is in a method now and the
run-time pin still stops it). With the checker on, that file again and
nothing else that was accepted before:
`tests/integration/operand_kept/kept_interface_in_element.iron`, which
the operand rule already rejected, gets a second error for its loop
(`go(b.s, field)` in `for b in xs`), and
`compile_fail/borrow/operand_callee_iterates_element` is answered by
this rule before the operand rule. The first is right to run in a
default build, where the callee holds what it was given (#1522): the
rule does not know that, and the test that uses the file builds it in
the default mode). No library file and no example is hit.

Evidence at the time of the change: 36 fixtures
`tests/compile_fail/borrow/for_element_*.iron` (22 on every build, 14
`for_element_by_*` with the checker), each of which
`tests/integration/borrow_for_element_memcheck.sh` builds without the
rule and runs under valgrind: 35 invalid reads and one stop at a bounds
check on the stale value; `borrow_accept/for_element_near_misses.iron`,
accepted in the three modes and clean with leak checking; the `elemwrite`
area of the generated test (`prog_fuzz_borrow_elemwrite`), which draws
the element type, the place, the change, who makes it and a near miss,
and checks the verdict in each case and, for a change by a callee, that
the unchecked build does read freed memory.

Not closed by the checker (accepted, `tests/integration/borrow_for_element_gaps/`,
which the memory test pins as accepted, and as running clean or with an
invalid read):

- a default build checks the body of the loop only. A change by a callee
  is accepted there, as every other B3 case is, with no pin to stop it at
  run time. Since #2136 the generated code keeps the element where the
  variable is only lent to the call that replaces it or matched by the
  arm that calls it (`for_element_by_lent_callee`,
  `for_element_by_match_callee`: the memory test runs both clean without
  the hint). A variable that is read again after the change read freed
  memory (12 other `for_element_by_*`) until the element was kept for
  the round (#2287, "A `for` variable is kept for the round"), and in a
  loop over an array of fixed size or a bounded vector until the loop
  owned its copy of the array (#2136, "The copy a loop over an array
  owns").
  `for_element_by_type_match` runs clean since #2236;
- a method called through an interface, a function value read out of
  storage, a `shared` list kept in a field, a callee without a body: the
  rows of "Not followed" for B3, which for a change of the list end at
  the pin and for a change of an element ended at nothing. Closed by
  #2135, next section, but for what is listed at its end; the function
  value listed there is kept for the round since #2287.

**The fix offered.** `borrow_fix.c` offers "Loop over `xs.copy()`" for a
`for` hold (for an array of fixed size, a copy bound before the loop).
For the errors of this rule it is labelled `changes-effect-order`, not
`keeps-behaviour`: the program as written reads the element after it was
replaced (freed memory, or the new value), the fixed one reads every
element as it was when the loop started, and no run-time check stood
between the two. The generator knows the errors by the label of the loop
(`ELEMENT_LABEL`); `test_borrow_fix_behaviour` runs every fix it labels
`keeps-behaviour` before and after and failed on 55 of them until then.

### A function value followed to the loop that runs it (#2372)

A function that runs a `for` loop and calls a function it is given in the
loop gives its caller a hold on what it loops over (6.9.7). Which loops
those are was read by three walks of the callee's body, written one issue
at a time: the parameters it iterates (`iter_during_visit`, a bit for each
of the first 64), the lists under its receiver (`self_iterated_during`, the
method's own loops only) and the globals (`global_loops_during`). Each
followed a function value that is handed on through some of the calls that
hand it on, and no two through the same ones. Accepted in strict mode, on
main, with the function given replacing a part of an element of the list
(the round keeps the element since #2287, so most of them ran clean; with
`pop()` the loop over a view reads freed memory and the loop over the list
stops at its pin):

| the route | what was missing |
|---|---|
| a method loops over a list of its receiver and hands the value to a method (`rn.run(f)`) or to an `init` (`K(f)`) | the walk for the receiver read calls of functions only; and `calls` was not relayed through an `init` at all (`borrow_callorder.c`), so a function that hands its parameter to an `init` that calls it did not call it |
| a method hands the value to another method of its receiver, or of a field of its receiver, which loops (`self.walk(f)`, `self.inner.walk(f)`) | the loops under a receiver were those of the method called, never of what it calls |
| a method hands the value and a view of a list of its receiver to a function that loops over the view | the same |
| a method (not static), an interface method or an `init` loops over a view it is given | the bit of a parameter counted the receiver and was read as the index of an argument; for an interface method and an `init` the parameters were not read at all |
| a function hands a slice of its view, or a static method hands its view, to the one that loops | an argument was followed when it was the parameter's name, and a callee when the call was a call of a function |
| a function gives the one that loops a lambda that calls the value (`each(func() { f() })`, or `val k = func() { f() }` and `each(k)`) | the lambda was read for the loops around the call that is given it, not for the loops of the callee that runs it |
| the loop is over a list of a `var` parameter (`for s in o.xs`, `o.walk(f)`) | only a parameter that is itself the list was a loop over a parameter; a parameter that is not `var` is lent for the call, which reports the change already |
| the list is a parameter after the 64th | the bits |

**One fact.** `loops_during(table, decl, fparam)` (`borrow_structural.c`)
is what all three were for: the loops `decl` is running while it calls the
function it is given for `fparam`, as `decl` names them (`Loops`). A loop
is over

- a parameter, or a list, a map or a set reached from the receiver or
  from a `var` parameter by a path of fields and elements (`UnderLoop`:
  the root and the path; no path for a parameter that is itself the
  collection, whose kind the caller's argument says);
- a global (`GlobalLoop`, as before; a global `shared` list is named with
  its `items` step, as a call that is given one names it).

One walk of the body (`loop_walk_visit`) finds the loops around each call
of the value and around each call that hands it to a callee whose summary
says it calls it: a function, a method, every implementation of an
interface method, an `init` (`target_of`, `bodies_of`). Such a call is a
relay (`LoopRelay`): the loops of that callee are loops of `decl` where
`decl` can name them (`loop_relay`). A parameter the callee iterates is
the argument `decl` gave for it, read as the iterable of a loop of `decl`
would be (`loop_site`: its own parameter, a view or a slice of one, a
place under its receiver or under a `var` parameter, a global). A place
under the callee's receiver or `var` parameter is that path under what
`decl` gave (`under_place`), which is again a place under `decl`'s
receiver or `var` parameter, or a global. A global is itself. Anything
else is a local of `decl`, which the function its caller gives cannot
reach by a name. A lambda the callee runs (`lambdas_run_by`, or bound to a
`val` and given by name) that calls the value is inside the callee's loops
as well: the walk keeps the calls it is inside such lambdas of
(`LoopFrame`), and a call of the value there is a relay through each.

The relays are applied until nothing is new, so a chain of any length is
followed and one that comes back to a function ends: the places are paths
of at most `PLACE_MAX` names of the program. Every function a value
reaches is walked once for a program (`g_loops`, by the parameter node).

A method that hands the value on to itself down each of k list fields of
its own type runs its loop under k + k*k + k*k*k paths from the receiver.
Each is a loop the caller holds, and each is looked up by a hash of the
path (`Loops.seen`): looking for it among all those found made the check
of 32 such fields take 20 s (0.6 s now, 0.4 s on main, which follows
none of them). `test_borrow_loop_paths_scaling` holds the ratio of the
instructions for 16 fields against 8 under 9 (5.3; 29.2 without the hash).

**Read by** `callee_loop_holds`, for a function given by name
(`function_value_restructures`) and for a lambda (`start_call`) alike: the
holds are made from the caller's arguments and receiver as they were
before (`arg_loop_hold`, `view_arg_hold`, `under_place`), in the order
arguments, receiver, globals, so the reports of the programs that were
rejected before are the ones they were. The callee is the declaration the
call runs, or the signature of an interface method and so each of its
implementations, or an `init`.

**`calls` through an `init`.** `runner_of` in `borrow_callorder.c` is the
callee whose summary says what it does with a function it is given, for
the four places that asked (`relay`, `lambdas_run_at`, `bound_lambdas_at`,
`lambda_calls_visit`): the `init` of a type that is constructed, by a call
or by `T(...)`, is one. Without it `over(f)` that does `val k = K(f)` did
not call `f`, whatever `K` does with it.

**The cache.** `iron_borrow_param_loops_hash` is the hash of the fact, for
each function parameter of a callee: it replaces the mask, the flag for the
receiver and the hash of the global loops. The rules version is raised.

**Not followed**, as before, each accepted in strict mode: a receiver or an
argument that is a handle (`h.walk(f)` with `h` a `shared H`: the handle
may be pointed elsewhere under the call, #1731), a `shared` list kept in a
field, a path of more than `PLACE_MAX` names (the hold is not made), a
value that reaches the callee through a `var`, a field, a list or the
result of a call (#1522), and a callee whose target the call does not show
(a function value that is called with the value: `k(f)`). The routes of
the function value itself (a lambda bound to a `var` or called where it is
written, a function value called with it, the result of a call, a field, a
global `val`) are #2582. Over a view parameter they are rejected: #2551
holds a view against a function value it cannot name, and a lambda called
where it is written runs there (#2696,
`compile_fail/borrow/for_element_by_callee_loop_immediate_lambda.iron`,
which was the pinned gap `callee_loop_immediate_lambda`). Over a global list they are accepted
and stop at the pin of the loop at run time. A loop under an element of a view
parameter (`for s in v[0].arr`) was not a loop under a parameter, since
only the receiver and a `var` parameter rooted a path: it is one since
#2607 ("A loop under an element of a view parameter", below); a call in the initializer of a
global is not checked by B3 at all (#2608); a list behind a field of
interface type that an `is` test narrowed gives no place (#2609).

**Tests.** `tests/compile_fail/borrow/for_element_by_method_loop_handed_*`,
`_method_relay_*`, `_method_view_param_loop`, `_function_relay_method_view`,
`_static_method_relay_view`, `_interface_view_param_loop*`,
`_view_slice_relay`, `_init_*loop`, `_wrapped_lambda_*`, `_var_param_*`,
`_shared_list_relay`, `_view_param_past_64` (21, rejected in the three
modes; 18 were accepted by main, `_init_loop`, `_shared_list_relay` and
`_interface_view_param_loop_pop` were rejected and are kept as guards); near misses in
`borrow_accept/for_callee_chain_near_misses.iron`, which runs clean under
valgrind in both builds; `prog_fuzz_borrow_values` draws who loops and who
calls (`route`) for a callee that loops: handed to a method or an `init`,
the loop in an `init`, a static method, the receiver, a field of the
receiver, a lambda, a `var` parameter.

### The variable of a `for` loop views its element (#2135)

#1538 left four routes by which an element is replaced under its loop and
nothing is reported, with `strict`: a `shared` list kept in a field (even
with the assignment written in the body of the loop, on every build), a
method called through an interface, a function value read out of storage,
a callee without a body. Each read freed memory under valgrind. They have
two causes, and two changes close them.

**No place for a `shared` list in a field** (`borrow_structural.c`).
`place_of` stops at a handle after the first step, so `for s in l.lines`
started no hold and `l.lines[0] = v` was no change of anything. The list
is still not held: the field may be given another list, and the pin
answers for it at run time. Its elements are: `start_for_shared` starts a
hold for `element_change()` alone (`Hold.elements_only`), named
`l.lines.items`, and `shared_place` names what a statement writes behind
`shared` handles kept in fields (`Place.through_shared`; such a place is
compared with these holds and with nothing else, and what follows a
handle counts as stored behind it, as what follows a growable list does).
Only statements of the body of the loop are compared, so this is the
every-build error of #1538 and nothing more. The hold is not started when
the body assigns a handle on the way to the list (`repoint_visit`), whose
name then stands for another list. A callee that points the handle
elsewhere is not looked for: the same path names another list after it,
and `l.lines[0] = v` after `l.reset()` is rejected although the list it
writes is not the one the loop is over (when the old list had no other
holder the loop reads freed memory anyway).

**Changes B3 cannot read from a body** (`borrow_operands.c`, `note_loop`).
The structural rule reads what the body of a callee changes; an interface
signature, a function value and a function without a body have none.
The operand rule has had the list of what each of those may change since
#1522 (`iron_borrow_structural_writes_of`, `node_changes`: the
implementations behind a signature, `IRON_OPW_UNKNOWN` for a function
value, the summary or the `//iron:changes` line of a function without a
body, `IRON_OPW_HANDLE` for a change behind a handle), and a flow that
holds a place while a binding views it: the arm of a `match` (#1571). The
variable of a `for` loop is such a view, of its element, for one round. So
a loop over a list, a `shared` list, an array of fixed size or a bounded
vector whose elements own memory and that is a place is entered in the
same table (`ViewMatch.loop`), its variable as a view that is bound anew
at each round (the flow engine declares it at each round, which clears
what the round before left), and the flow reports, with the checker:

- a change that may reach the element, then a read of the variable in the
  same round;
- the variable lent to the call that makes it;
- a task that reads the variable while it may be made.

What counts as reaching the element (`steps_meet` with `Hold.round_min`,
and `view_sink`):

- the path of the change must cover the element of the outermost loop the
  variable is read out of. A change of the list itself, or of a place
  around it, is left where it was: the pin stops it at run time, and the
  structural rule reports it when it can read it. The lists of changes do
  not say whether a list is added to or removed from, so nothing exact
  could be said about it here. The exceptions: an array of fixed size,
  which has no pin and for which a change that names it is its
  replacement; a function without a body (`summary_only`), whose summary
  names the argument and not what it does under it (`Path.opaque`);
- not a number, a Bool or a plain enum written into it, and not what lies
  behind a growable list stored in it, as in #1538;
- a call through an interface is read from the list of each
  implementation (`Change.impl`), not from the list of the signature,
  which starts with the summary's `globals(w: g)` entry, the global as a
  whole. That entry is why the structural rule never read a signature
  (it would reject a method that only assigns `g[0].v`); the lists of
  the implementations have the steps. Every other client of the
  signature's list reads what it read before;
- an entry of a list of changes that an earlier entry covers is kept
  (`Iron_OperandWrite.covered`, `add_write`). A list used to drop it:
  `xs[..]` after `xs`, since every client asked "is this place changed"
  and the entry for `xs` answers. The loop asks "is an element
  replaced", which the entry for the list does not answer (it is left to
  the pin). So a method that adds to the list on one path and replaces an
  element on another had the list `xs`, and was accepted; and the list of
  a signature, which starts with the global as a whole, lost what its
  implementations replace, so a function that calls through an interface,
  or a method called through a second interface that does, had nothing
  for the loop (8 shapes found by probing, each an invalid read). The
  kept entry is shown to the list of a caller (`write_sink`), which keeps
  the mark, and to the loop (`g_loop_walk`); `callee_changes` gives it to
  no other client, so every other rule reads the lists it read before.
  A stub states it after the entry that covers it (`handle{Cell}.xs
  handle{Cell}.xs[]`), and the list a consumer reads from the stub marks
  it again: the stub and the source give the same verdict
  (`stub_changes_fuzz_globals` seeds 62 and 212 disagreed without it). At most `COVERED_MAX` are kept under a
  list; past that the covering entry is marked `opaque`;
- a function value reaches a mutable global and a local that a closure or
  a pointer of the function shares, as for the operands of the call that
  runs one (`later_sink`). It is not taken to reach a list behind `self`,
  a `var` parameter, a pointer or a handle: `for r in self.rules { if
  r.applies(q) { ... r.adjust(t) } }` and `for f in self.handlers { f(x)
  }` are how rules and handlers are written
  (`tests/conventional/accept/objects/price_rules.iron`,
  `accept/generated/field_func.iron`: the first version of this rule
  rejected both). A place given to a function value by value is not
  replaced through the argument (E0395);
- a parameter of the function that is run is not counted: the call that
  gives it is where its changes are known, and the callee's loop is held
  there (#1723);
- two names that the callers of the function can tell apart or not (its
  receiver, a parameter, a global), changed by a statement of the function
  or by a callee whose body is read: the structural rule lists the pair as
  a clash and reports the call that gives one place for both
  (`for_element_by_clash`), so the function itself stays accepted;
- two handles may hold one list: a change behind a `shared` handle is
  compared by the type of what the handle refers to, also when both paths
  start at the same variable (`l.lines` and `l.other`). The twin of a
  `shared` list is no near miss.

A site the structural rule has reported gets no second report
(`iron_borrow_violation_at`). Nothing here is an error of every build:
the body of the loop is read by the structural rule, which is.

Why the read is waited for here and not in #1538: that rule reports a
change it has read in a body, which is certain. These changes are only
possible ones (any implementation, any function value), and a loop that
calls such code after it is done with its variable is common and safe.
The flow is the one the `match` rule already has.

What the change rejects in the repository, counted over every `.iron`
file with main's compiler and this one (`compare_compiler_output.sh`, the
three modes): in a default build, nothing but the fixtures of this
change; no generated C differs. With the checker on, one program that was
accepted: `v4/regressions/for_kept_function_run_later.iron`, a documented
gap (a kept function value that replaces the global list of the loop it
is run in; it is out of `elide_parity_known.txt` and `traps.txt` records
the gain). Two programs that were rejected get a second error:
`for_iface_list_new_impl_by_callee.iron` (its last loop, where a method
called through an interface replaces an element) and
`keeper_runs_list_change.iron` (the call of the keeper, beside the lambda
the keeper rule already reported).

Evidence: `tests/compile_fail/borrow/for_element_shared_field*.iron` (5,
on every build) and `for_element_by_shared_field_method`,
`for_element_by_interface_*` (7), `for_element_by_function_*` (3) with the
checker; `borrow_for_element_memcheck.sh` builds each without the rule
and runs it under valgrind (an invalid read in each but
`for_element_by_function_value_lent` when the rule merged; since the
round keeps the element, #2287, 13 of the 16 run clean, two stop at the
pin and `for_element_by_interface_fixed`, a fixed array, read freed
memory until the loop owned its copy of the array, #2136);
`borrow_accept/for_route_near_misses.iron` and
`for_route_callee_near_misses.iron`, accepted in the three modes
and clean with leak checking; the area `elemroute` of the generated test
(`prog_fuzz_borrow_elemroute`), which draws the route, the element, the
change and a near miss and checks the verdict in each mode and the read
of freed memory.

Not closed (`tests/integration/borrow_for_element_gaps/`, pinned as
accepted with an invalid read):

- a function value that replaces an element of a list behind `self`, a
  `var` parameter, a pointer or a handle is still accepted: rejecting it
  rejects the loops over rules and handlers above. It no longer reads
  freed memory, because the generated code keeps the element for the
  round (#2287, "A `for` variable is kept for the round";
  `borrow_accept/function_value_field_list.iron`, which was pinned here
  as a gap, and `for_round_keep.iron`). What that keep leaves out is
  listed there (#2326);
- (closed by #2288, next section: a bounded vector emptied and a place
  around a fixed array replaced by a route the structural rule does not
  read; the mark of "anything under it" and what a function whose line is
  `all` changes far from its arguments, through a library stub.) An
  `extern func` of a program states nothing and is taken to change
  nothing, #1132: the `//iron:noborrow` function that calls it answers
  for it;
- a loop written in the body of a task: the flow does not enter a task
  (the thread rule rejects the programs tried, E0380);
- the callee of a call that is the loop variable (`for f in fs { f() }`
  with `f` replacing `fs[0]`): not counted as lent, as for a `match`.

### A loop that no pin protects, and what a stub says after `all` (#2288)

#2135 left three shapes accepted with `strict` that read freed memory,
each for a fact the lists of changes did not carry. Probing them found a
fourth, on main as well. All are in `borrow_operands.c`.

**A list that is only added to** (`Iron_OperandWrite.adds`, `Path.adds`).
An entry of a list of changes named a place and not what is done to it,
so `bv.push(x)` and `bv.clear()` were the same entry `bv`. A loop over a
growable list leaves both to its pin. An array of fixed size and a
bounded vector have none: measured with valgrind on main, a method called
through an interface that empties the vector (`clear`, `pop`, `remove`),
assigns it, assigns the object it is stored in, or empties or assigns the
list on the way to it (`for s in boxes[0].arr` and `boxes.clear()`,
`boxes[0] = Box()`) is an invalid read in each case, and `push` or
`insert` on the vector or on the list on the way runs clean. The entry of
`push`, `insert` and `spare` on a list now says `adds`
(`builtin_changes`); it goes through callers as the other marks do
(`callee_changes`, `write_sink`), and two entries for one place keep it
only when both say it (`add_write`). The list of an interface signature
starts with what its summary says, a global as a whole: that entry says
`adds` when the lists of the implementations that name the global itself
all do (`iron_borrow_operand_write_summary`), or a function that calls
through the interface would lose the fact. Every reader but the loop
takes the entry as it took it before.

**The loop** (`Hold.round_unpinned`, `steps_meet`). The hold of the
variable of a loop whose outermost list is an array of fixed size or a
bounded vector counts a change of the list or of a place around it,
unless the change says `adds`. This is the rule the structural rule has
for the changes it reads (`Hold.fixed`: the array replaced, a bounded
vector that loses elements, a list on the way that loses the element),
for the routes it does not read. A loop over a growable list, or over a
list stored in a place, is as before: `xs = []`, `g = G()` over `g.xs`
and `gs.clear()` over `gs[0].xs` stop at the pin (probed).

**The next round** (`Hold.round_copied`, the fifth plane of the flow
state, `ViewMatch.next_round`). #2135 reported a change that is followed
by a read of the variable in the same round, since "the element of each
round is read when the round starts". That holds for a list. A loop over
an array of fixed size or a bounded vector walks the bytes it copied
when it started: `for s in arr { println(s); c.go() }` with `go`
replacing `arr[1]` was accepted, on main too, and the second round read
the String that was released (also for `bv.clear()`, `g = G()` over
`g.arr`). A change that hits such a hold inside a round sets a mark that
the next declaration of the variable reads; the mark is cleared where
the loop is entered (its iterable is evaluated), so a change before the
loop, or in an earlier run of it, is nothing. Leaving the loop after the
change (`break`, `return`) never reaches the declaration and is accepted.
It is reported when the flow is done, and only if no read after the
change in the same round was, which says more. The index is not
compared, as everywhere in B3: `go` replacing `arr[0]`, which the loop
has read, is rejected too. The nested forms (`for g in gs { for s in
g.arr { ... } }`) were rejected already: the inner loop reads `g` again
at each round.

**What a stub says** (borrow format 9; `list_text`, `far_text_stub`,
`stub_changes`). A stub had no word for three things the lists have, so a
consumer of the stub accepted what a build with the library's source
rejects:

- `adds` is written `+` after the place and "anything under it"
  (`opaque`: a callee without a body, more than `COVERED_MAX` places
  under one entry) `*`. A bounded vector type is spelled in a line now
  (`[String; <=4]` was refused for its `<`), so a library function that
  adds to one it is given is told from one that empties it.
- a list that cannot be written was `all`, which the loop took to reach
  what the call gives the function and nothing else
  (`stub_all_reaches`), since a library cannot name a variable of the
  program. It can reach one all the same: by running a function it kept
  (the issue's shape 3, `keep_only(redo)` then `swap_run(calm)` in the
  loop), through a handle it kept (`wipe_board`, an invalid read through
  the stub on main), through an implementation or a block of the
  program. The line now goes on after `all` with the entries that are no
  change of the receiver or of an argument, each as in a list
  (`runs`, `calls(I.m)`, `blocks`, `globals`, `global(..)`,
  `handle{T}..`); a global whose types cannot be written is
  `global(NAME){}*`, a place behind a handle whose steps cannot be
  `handle{T}{T}*`, and `unlisted` says that one could not be written at
  all or that the list itself is "anything". The reader keeps the entries
  after the `all` (`Iron_OperandWrite.listed`, which `add_write` reads),
  the loop reads them as any others, and takes an `all` without `listed`
  (one followed by `unlisted`, one of a stub of format 8) for anything.
  Every other rule reads `all` as it did.
- a type in a line is spelled as the checker saw it
  (`iron_type_to_string_as_checked`). The stub is written after the
  backend has turned every `[T; N]` into `[T; <=N]`
  (`iron_type_fixed_arrays_as_bounded`), and a consumer's checker holds
  the two for different types: spelled as the backend has it, a change of
  an array of fixed size behind a handle would be compared with a type
  the consumer never has. `Iron_Type.array.was_fixed` keeps which one it
  was.

Three things the rule leaves alone, each found by probing for a program
that is rejected and runs clean:

- a loop over an array read out of a `get` of a map that hands out a
  copy (`in_map_copy`): the loop walks the copy, which nothing names;
- a loop whose body never names its variable (`loop_reads_variable`): the
  next round reads nothing;
- an entry that says `adds` and ends at a bounded vector, under any loop
  (`steps_meet`): a bounded vector stored in the element is stored inline,
  so adding to it frees nothing the variable has. For a growable list in
  the element the entry is counted as before (its buffer may move).

What it rejects in the repository is counted in the pull request of #2288
(`compare_compiler_output.sh`, the three modes).

Evidence: `tests/compile_fail/borrow/for_element_by_interface_bounded_*`
(4), `_array_*` (3), `_fixed_next_round` and
`for_element_by_function_value_bounded_drained`, each of which
`borrow_for_element_memcheck.sh` builds without the rule and runs under
valgrind (an invalid read in each);
`borrow_accept/for_unpinned_near_misses.iron`, accepted in the three
modes and clean with leak checking; the area `elemunpinned` of the
generated test (`prog_fuzz_borrow_elemunpinned`: where the vector or the
array is, the route, the change, a near miss, and `late`, the change
after the last read of the round); `stub_runs.sh` (`kept_run_later`,
`kept_handle`, `bounded_added_to`, `bounded_emptied`,
`more_than_the_list_keeps`, a stub of format 8, each with the same
verdict against the stub and against the source).

Not closed:

- a function value still reaches a global and a shared local only, so a
  bounded vector behind `self`, a `var` parameter, a pointer or a handle
  that a function value empties is the gap of #2287, as for a list;
- the interface routes through a stub cannot run today: a value of a
  program type given to a library function as a library interface is
  dispatched over no type (#1625), so `calls(I.m)` after `all` is
  compared by verdict only;
- a library global named without its types (`global(NAME){}*`: a generic
  instance, `Map`, `Set`, a function type, a type of another package) is
  compared by name only, so it hits no list of the consumer that the
  global's object also reaches. No failing program was written for it:
  the consumer would have to hand the library a handle that the library
  stores under such a type. Taking the entry to hit every list behind a
  parameter, the receiver, a pointer or a handle was tried and rejected
  consumers that the source accepts;
- a loop over a view (`for s in bv.view()`, a `val v = xs.view()`) whose
  list is changed through an interface or a function value: its own
  issue, on main as well.

### A view is named by the list it is a view of (#2204)

B3 names a list by a binding and a path of fields and elements
(`place_of`). A view had no name: a loop over `xs.view()` started no hold,
and `m[0] = v` through a `ViewMut` was no change of any list. So the rule
of #1538 could be walked around with `.view()`: the loop variable is still
the element as it sits in `xs`, a function the body calls replaced it, and
every mode accepted a program that read freed memory. A view does not pin
its list either, so a list that a callee added to under such a loop was
read in the buffer it had left, with no stop at run time. (Since #2357 a
loop over a view of a list made in the loop header is lowered as the loop
over the list and has its pin; see "A loop over a view of a list is the
loop over the list" below.)

`view_origin` (in `borrow_structural.c`) gives a view-typed expression
the expression it is a view of, and `place_of` goes on from there:

| The view | Is named by |
|---|---|
| `xs.view()`, `xs.view_mut()` | `xs` |
| `v.slice(a, b)`, `m.as_view()` | what `v`, `m` is a view of |
| a local `val v = <view>`; a local `var` that nothing in the program assigns or gives to a `var` parameter (`view_var_is_bound_once`, one walk of the program on the first `var` view met) | what the initializer is a view of |
| a `var` view that is assigned (#2427) | each view it may be where it is read, one reading of the site for each ("A view that has no one name") |
| the result of a function or a method the code names | its one view or list argument (the E0369 rule of `view_check.c`: the result comes from that parameter) |
| a view parameter | the parameter, a root the callers can name (`effect_root`): the call places it on the argument (`effect_place`), which may be a view expression or a list lent to the parameter |
| `m[i]` with `m` a view | an element of that list; of each list the flow says `m` may be a view of when `m` has no one name and a view is taken under the element (#2721, below) |

What follows from the name, with no rule of its own:

- `start_for`: a loop over a view holds the list as a loop over the list
  does, a view of an array of fixed size or of a bounded vector when the
  elements own memory (`Hold.fixed`). It is never `plain`: E0346 does not
  look at it.
- `loop_variable_place`: the variable of a loop over a view is an element
  of the list, so a list stored in it is a list inside the list.
- Effects: an owning value assigned through a `ViewMut` parameter is an
  `inside` effect rooted at the parameter, placed at the call on what the
  argument is a view of.
- Clashes: a callee that loops over a view parameter and changes a global
  has a clash; the call that gives it a view of that global is E0377. The
  callee takes its parameter for a growable list; the call knows whether
  the argument is a view of an array of fixed size (`held_view_of_fixed`)
  and then holds it as `fixed`, or not at all when the elements own
  nothing.
- A callee that runs a function it is given inside its loop over a view
  parameter, a view of a global or of a field of its receiver
  (`iter_during_visit`, `global_loop_of`, `view_arg_hold`).

**A loop over a view parameter against a change made through an interface**
(#2726). The clash above was listed for a change the callee makes by
itself or by a function it calls by name. A change it makes by a method
called through an interface was passed over: `routed_changes` gives what
an implementation changes to the holds of views alone (`views_only`,
#2376), because a loop over a list has a pin that stops the program, and
the rule for the variable of a loop (`note_loop` in `borrow_operands.c`),
which holds the element against such a call, has no place for a view
parameter. A loop over a view parameter has no pin, and its variable is
the bytes of the element where the caller's list has it, copied at the
start of the round without a retain:

```iron
func walk(v: View[Holder], var c: Change) {
    for s in v {
        c.go()                  // Doer.go replaces xs[0]
        println(s.note)         // reads what was released
    }
}
walk(xs.view(), c)              // accepted, and read freed memory
```

So the `for` hold of such a loop (`Hold.view_loop`, set by `start_for`
when the place of the iterable is rooted at a view parameter: the
parameter, a slice of it, a `val` bound to it, and a list or an array in
an element of it, `for s in v[0].arr`, `for s in h.items` in `for h in
v`, which the rule for the variable of a loop cannot name either) is held
to a routed change as a view is (`round_held`): `note_clashes` lists a clash "holds `v` in a loop while
`xs` is changed", and the call that gives the view places it as any other
clash of a loop (`clash_hold`, `held_view_of_fixed`), handed on through
callers that pass their own view parameter, through methods and through
`signature_clashes`. A routed change that lands under the parameter
itself is reported in the function. The routes are those of `routed_of`:
a method called through an interface by the function or by what it calls
by name, and a `drop` or `copy` block that calls through one
(`block_changes`).

As for the loop over a list (manual 6.9.7), the rule waits for the
variable: the hold counts for a call only when the variable of the loop,
or a binding that views the element through it, is used after the call
before the next round starts, is named in the receiver or an argument of
the call (a lambda written there included), or is named in a task. That
is asked of the rule for the variable of a loop
(`iron_borrow_operand_round_reads_after`, "The variable of a loop over a
view, for the callers" in `borrow_operands.c`), which walks the function
once with the bindings that rule uses (`note_match`, `note_for`,
`note_bound`) and a flow with one bit for each call written in the body
of such a loop, set at the call, cleared where a round starts, read where
a binding is used (`operands_used`, the uses of the rule itself). A loop
over a part of the variable of another (`for s in h.items`) has rounds of
its own, and a use of its variable is a use of the outer one as well
(`ViewMatch.outer_round`). A loop over an array of fixed size or a bounded
vector that is not a view walks the elements as they were when it was
entered (#2288): its bits are cleared where the loop is entered and not
where a round starts, so a use in any later round follows the call, as
the manual says for such a loop. A loop over a view made out of the
variable of another (`for s in h.parts.view()`, a slice of one) reads
that variable where it sits on every round: the start of each of its
rounds is a use of the outer variable, so a call in it is followed by a
read whenever another round follows.

A call through an interface that is written in a lambda is asked about
at the call of the loop that runs the lambda (`Structural.sites`: the
call of a lambda bound to a `val`, `run_bound`, and the call a lambda is
an argument of, `inline_sites`), when no lambda between names the
variable or a binding that views the element
(`iron_borrow_operand_round_named_in`): `run(func() { gc.go() })` after
the read is accepted, before it is E0377. A lambda that names the
variable counts as a read, wherever the name is.

It answers "read" for what it does not follow: a call in a task, a loop
written in a task, a flow that does not end. A `drop` or `copy` block is
placed by the type of an expression and not by the flow: under such a
loop it counts whatever the read.

What is compared at the call is what `effect_hits` compares for a loop: an
element or a part of it replaced when the old value owns memory, a list or
a builder inside the element changed, and the list itself added to,
removed from or replaced. The last three were E0377 already where the view
is read again (the hold of the view, #2376); with the loop left after the
read (`c.go(); use(s); break`, the list emptied) they were accepted and
read freed memory. A list that is only added to moves its buffer and
releases nothing the variable refers to: rejecting it is more than is
needed, and the same as for the callee that makes the change by name.

**A function given beside the view** (#2726). `walk(xs.view(), via)`
where `walk` runs `f()` in its loop over the view and `via` calls through
an interface: the holds of the callee's loops (`callee_loop_holds`) were
compared with what the function given changes by name and not with what
it changes through an interface, for the same reason as above. The hold
of a loop over a view argument (`Hold.view_run`, `view_arg_hold`) is now
compared with the routed changes of the function given, named or written
as a lambda at the call. What the loop reads after it ran the function is
not asked (the summary of the loops of a callee, `loops_during`, does not
say): the call is E0377 as it is when the function given makes the change
by name, and as it is on main when the parameter is a list.

The view and the function need not be given at one call: `outer(f) {
walk(xs.view(), f) }`, `outer(via)`. The loops a callee runs around its
call of a function parameter (`loops_during`) now say which are over a
view (`UnderLoop.view`, `GlobalLoop.view`, set by `loop_site`, kept
through `loop_relay`; one entry for a place, and a loop over a view of it
is news once for the fixpoint), and `callee_loop_holds` gives such a hold
`view_run`. A loop over an array of fixed size or a bounded vector by its
name walks the elements as they were when it started, and such a change
is E0377 for it whenever another round may follow (manual 6.9.7):
`outer(f) { for s in xs { f(); use(s) } }` with `xs` a bounded vector and
`outer(via)` was accepted (it read freed memory until the copy kept what
it copied, #2136), and is held the same way (`fixed`). A growable list is
pinned and its round keeps the element: that loop is left as it was. A list given for a
`var` parameter that the callee makes a view of (`outer(var l, f) {
walk(l.view(), f) }`, `outer(xs, via)`) is held as the view is: the entry
of the parameter says `view`, and `loop_relay` keeps that when the
argument one function up is a list.

**An array of the caller's** (#2726). The same gap as for the view
parameter, without a view: a loop over an array of fixed size or a
bounded vector under the receiver or a `var` parameter (`for s in
self.items`, `for s in l`) is one the method cannot name as its caller
does, and a change made through an interface by a function it calls by
name was passed over (`gb.each()` was accepted; written in the loop
itself, `gc.go()` was E0377 already by the rule of the loop variable, and
so was the helper under a loop over a global array). Since #2136 the
copy such a loop walks keeps what it copied, so what the rule refuses
here is the loop going on over the elements as they were, as the manual
says for these loops, and no longer a read of freed memory. Such a loop gets `view_loop` too
(`caller_root`), and is asked about its rounds in the same way; the flow
clears its bits where the loop is entered, since it walks a copy.

**A view with no one name given to a callee that loops** (#2726). The
second walk places the clashes of a callee on each view a `var` argument
may be (`hold_under_view`). For a loop of the callee (`HOLD_FOR`) it knew
a view of a growable list only: `var w = zs.view()`, `if c { w =
xs.view() }`, `walk(w)` with `xs` an array of fixed size or a bounded
vector and `walk` replacing its elements under its loop was accepted, by
name as through an interface, and read freed memory where the element
holds an interface value. Such a view is now held as the loop over the
array is (`fixed`), when a copy of an element refers to memory.

**Tests.** `tests/compile_fail/borrow/for_element_by_interface_in_view_param_loop*`
(12) and `for_element_by_view_param_var_fixed`, each accepted by main and
reading freed memory there;
`for_element_by_interface_under_view_param_inner_list` (a pinned list in
each element: accepted by main, and the round keeps the element);
`for_element_by_interface_under_view_param_fixed_array`,
`for_element_by_interface_function_given_bounded_loop`,
`_bounded_var_loop` and `for_element_by_interface_receiver_bounded_loop`
(a loop over an array that is not a view: accepted by main, and the loop
goes on over the elements as they were); near
misses in
`borrow_accept/for_view_param_route_near_misses.iron` (the variable read
before the call, not read, read on another path, a number or a copy taken
before the call, another list, the loop left before the view is read
again, the call in a lambda run after the read). `tests/integration/for_view_param_route/matrix.py` writes the
shapes (the kind of list, how the function loops over what it is given and
who it is, the route, the change, the use of the variable, the kind of
element, how the caller names the view) and holds each to: E0377 where the
element is changed through an interface with the variable read after the
call, lent or read by a lambda called after it; accepted where the
variable is read before the call only, not at all or on another path, and
where another list is changed; no memory error in what is accepted.
`test_for_view_param_route_matrix` runs one program in thirty-one.

**What it leaves.** Three shapes are rejected that run without a memory
error (#2750): a function given beside the view that makes the change
through an interface when the loop of the callee reads its variable
before it runs the function or not at all, a lambda run in the loop that
names the variable before its call through the interface, and a `drop`
or `copy` block as the route with the variable read before it. A lambda bound to a `val` that loops over its own view
parameter: the parameter is not placed on the argument where the lambda is
run (`run_bound`), by name or through an interface (#2696; the cells are
in `KNOWN_GAPS` of the matrix). A loop under an element of a view
parameter (`for s in v[0].arr`) with a function parameter run in it was
left here and is closed by #2607 (next section).

### A loop under an element of a view parameter (#2607)

`func first(v: View[HF], f: func() -> Void) { for s in v[0].arr { f(); read s } }`
called as `first(hfs.view(), change)`, with `change` replacing
`hfs[0].arr[1]`, was accepted in every mode. What a function loops over
while it runs a function it is given (`loops_during`) is a parameter, a
global, or a path from a root the caller can name (`under_of_place`), and
the roots were the receiver and a `var` parameter. A parameter that is not
`var` was left out because it is lent for the call or is a copy: true of a
list or an object given by value, false of a `View` or a `ViewMut`, whose
elements are the caller's where they lie.

**The rule.** A parameter of a view type roots the path of a loop as the
receiver and a `var` parameter do: `v[0].arr`, `v.slice(a, b)[0].arr`, a
`val` bound to the parameter, the part of the variable of a loop over it
(`for h in v { for s in h.arr`), a view of the part
(`v[0].arr.view()`), such a view handed on with the function
(`inner(v[0].arr.view(), f)`, by `loop_relay`), a method of the element
that loops over a list of its receiver (`v[0].rw(f)`). The call that gives
the view places the path under what the view is of (`under_place`, by
`arg_place`), and the hold is the one a loop under a `var` parameter
gives: nothing else is new. The function sees a view parameter as a view
of a growable list (`view_list`), so the element step of its path counts
as lying in the buffer of a list (`Place.stored`); the call knows better
when the argument is a view of an array of fixed size or a bounded
vector, and drops that count as `effect_place` does for an effect on a
view parameter (`effect_stored`, #2749).

**What stays accepted**, as for the same loop under a `var` parameter,
under the receiver or in the function that owns the list: with a growable
list as the part, the list the view is of may grow (a loop over a list
holds the buffer of that list, and `push` on a list on the way to it
releases nothing, manual 4.6) unless a loop over the view itself is
running, and an element replaced through an interface is the round's to
keep unless the loop is over a view of the part.

**The cache.** `iron_borrow_param_loops_hash` reads the same `Loops`, so a
callee that gains such a loop changes the hash of its callers' facts. The
rules version is raised.

**Tests.** `tests/compile_fail/borrow/for_element_by_callee_loop_under_view_*`
(14, rejected in the three modes; 12 were accepted by main, `_list_pop`
and `_nested` were rejected by other holds and are kept as guards; the
first was the pinned gap `callee_loop_under_view_element`);
`borrow_accept/for_view_element_route_near_misses.iron`, accepted in the
three modes and clean with leak checking in both builds;
`tests/integration/for_view_element_route/matrix.py`, the matrix of the
kind of part and of element, how the function loops, who it is, what the
view is of, the change and its route (4,210 programs;
`test_for_view_element_route_matrix` runs one in seventeen).

**One report.** A change of the source of a live view that names the
source is E0370 on every build (`view_check.c`, which runs first). The
statement gets no E0377 as well (`already_e0370`).

**What it rejects in the repository.** One file that was accepted.
`scripts/compare_compiler_output.sh` against main (`da34c880`) over every
`.iron` file under `tests/` and `examples/` (5,316): `check` in the
default mode differs for the 19 new fixtures and for no other file, and
the generated C of the 3,156 files the default mode builds is the same.
With `--borrow-check=on` and with `strict` one more file differs,
`tests/integration/type_match_view_for/view.iron` (#2192): a type match
on the variable of a loop over a view whose arm calls a function that
replaces the element. It is rejected now as the 13 other fixtures of
that directory are (`type_match_view_for_memcheck.sh` requires it; a
default build still accepts it and holds the arm's view at the element).

Evidence at the time of the change: 19 fixtures
`tests/compile_fail/borrow/for_element_by_view_*` (16, with the checker)
and `for_element_view_*` (3, on every build: a write through a `ViewMut`
in the body of the loop), which `borrow_for_element_memcheck.sh` builds
without the rule and runs under valgrind: 19 invalid reads;
`borrow_accept/for_view_near_misses.iron`, accepted in the three modes and
clean with leak checking; the area `elemview` of the generated test
(`prog_fuzz_borrow_elemview`), which draws the program of `elemwrite` and
then a loop over a view (as it is, bound to a `val`, sliced, the read-only
form of a writable one) or a write through a writable view.

Not closed:

- the result of a function value.

(A loop over a `var` view that is assigned, or given to a `var`
parameter, was not closed here: the hold of the loop names one list. It
is read once for each view it may be since #2427, see "A view that has
no one name".)

What this section left for a view that is not looped over, for the bytes
of a String and for a view of storage inside an element of a list that
grows is the next section.

### A view of an array that sits inside an element (#2749)

A function that writes through a view parameter (`m[0] = v`,
`m[0].label = v`) has an effect rooted at the parameter, and its place
counts the element step of the view as an element of a growable list
(`stored`, set by `place_of` through `view_list`): the function cannot see
what it was given a view of, and a list is the kind that moves. The call
places the effect on what the argument is a view of (`effect_place`,
`effect_behind`), and it kept that count. For a view of an array of fixed
size or of a bounded vector that is right as long as nobody asks where the
elements are. `element_change` asks: a place behind a list stored in the
element is not in the copy the loop variable is. So with the array inside
an element,

```
for s in ys {
    setv(ys[1].inner.view_mut())     -- inner: [Holder; 2]; setv: m[0] = Holder(8)
    println(s.inner[0].shape.label())
}
```

the place read `ys[..].inner[..]` with `stored` 3, "behind the buffer of a
list in the element", and the call was no change of the element. The same
statement written in the loop (`ys[1].inner[0] = Holder(8)`) names the
place with no such count and was E0377 already.

The call knows what the argument is a view of. `arg_place` names the
argument by one walk of the view (`view_list`) and says whether it ends at
an array of fixed size or a bounded vector; `effect_stored` then leaves
out the element step of the view and keeps what the argument's own place
counts (a growable list on the way to the array: `ys[1].kids[0].inner`
under a loop over `ys` stays behind `kids`, and is an element change under
a loop over `ys[1].kids`). A view parameter that is handed on is still a
view of a growable list for the function that hands it on; the call that
has the array decides. A function can assign an element of its view
parameter or a field of one and nothing further down (a method that
changes the element, a list in it, an element given to a `var` parameter
are E0235, E0266, E0267), so `stored` is 1 for every effect on a view
parameter and the test is the whole case.

Nothing else reads the count this way: `hold_under_view` and the views a
lambda was given add a callee's count only under a view of a growable list
or a view parameter, and `under_place` places a loop of a callee, whose
hold is not asked where its elements are.

**What it rejects in the repository.** Nothing that was accepted.
`scripts/compare_compiler_output.sh` against main (`fbf486ec`) over every
`.iron` file under `tests/` and `examples/` (6,586): `check` in the
default mode and with `strict` differs for the seven new fixtures and for
no other file, and the generated C of the 3,715 files the default mode
builds is the same (`--borrow-check=on` was compared two commits earlier,
at `412ebe35`, with the same result over 6,462 files).

Evidence at the time of the change:

- a matrix of 2,340 programs (ten outer lists: a local or global array,
  bounded vector or list, a field of a global, an array of arrays, two
  levels down; the array in the element of fixed size or bounded; thirteen
  routes; an element or a part written; five near misses): 348 that main
  accepted in every mode are E0377 with the checker, and no near miss
  changed. Built without the rule and run under valgrind: with main at
  `35f9e4c5` the 232 over an array of fixed size or a bounded vector read
  freed memory and the 96 over a growable list ran clean, the round
  keeping the element (#2287); since #2136 holds the places of the
  interface values under a loop over an array (`239ed1b5`) all 328 run
  clean. (The 20 that do not build are a lambda that captures a local
  array, #1768.) A loop over a view of the outer array kept nothing, and
  that program read freed memory until #2759 (`_over_view` below). The 40
  cells whose route is a method called through an interface were accepted
  with either change alone: #2725 gave such a call the effects of what it
  may run, and this change places them. With both, all 388 are E0377;
- seven fixtures `tests/compile_fail/borrow/for_element_by_fixed_view_*`,
  built without the rule and run under valgrind by
  `borrow_for_element_memcheck.sh` (`_over_view` read freed memory until the round of
  a loop over a view kept an interface value, #2759; all seven are kept), and `borrow_accept/for_fixed_view_near_misses.iron`;
- the area `fixedview` of the generated test
  (`prog_fuzz_borrow_fixedview`, seeds 1-300): 111 breaks made by a call
  (18 under a loop over a view), 20 written in the body, 169 near misses.
  With main's compiler the 111 are missed;
- a second reading of the change by programs written against it (1,896,
  among them 576 cells of outer list by rows by inner array by loop by
  write, each beside the same write made by index): no break of this
  kind accepted and no near miss rejected. Of the 105 it newly rejects,
  built with main at `239ed1b5`, 7 read freed memory (loops over a view),
  18 are stopped at run time, 78 run clean and 2 do not build (#1768).

### A view is held until it is last read (#2228)

A view is two words, a pointer into the storage of its source and a
length. It pins nothing and retains nothing, and before this rule it held
nothing either: `val v = xs.view()`, a call of a function that adds to the
global `xs`, then `v[0]` was accepted in every mode and read the buffer
the list had left. The always-on view check (E0370) sees a change that
names the source; what a called function changes it does not see, and
could not report: it is an error of every build, and what a function
changes is a "may" fact. This was the `view_callee` row of "Not followed".

**The hold.** `HOLD_VIEW` in `borrow_structural.c`: a view is held from
where it is taken to where it is last read, and compared with what is
called in between as a pointer to an element is compared with the call
that holds it. The flow is the one E0370 has (`view_check.c`): each view
value carries where it was made, a `var` that is assigned carries one
value for each view it may be, a read is an index, a loop, an argument, a
`return`, and "after" includes the next round of a loop and a `defer`.
`iron_view_live()` runs that flow for another reader: at each expression
and assignment it asks `may_change(event, origin)` about every view value
made by then, and when one that got "yes" is read later it tells
`live(event, origin)`. A call is asked after its own operands were read:
what a callee does to the source of a view it was given is the callee's
to answer for (the clash below).

`view_round()` is that reader. The first walk of the rule holds loops and
elements, as before, and notes whether the body mentions a view at all
(`saw_view`); only then is the flow run. `view_may_change` answers from
the Effects of the callee (the exact comparison below), and says yes
without looking for a call that runs a function or a lambda it is given
and for an expression whose `drop` or `copy` blocks reach away from their
value. When some view is read after some event, the body is walked a
second time (`view_pass`) with nothing held but those views at those
events (`views_live_at`): the callee's Effects, a function given by
name, a lambda written at the call or bound to a `val` (which gets the
holds of its call), an `init`, a block are compared by the code that
compares them with a loop or an element. So the second walk decides, and
the flow only says where to look; a function without a view costs one
test per node.

**What the hold is on** (`view_source_hold`): the place of what the view
was taken of, which is not a view: the list of `xs.view()` and of
`xs.spare(n)`, the String of `s.bytes()`, the one list, array or String
argument of a function that returns a view (E0369), a place read through
a view (`rows[i].items.view()` with `rows` a view: an element of what
`rows` is a view of), and for a view parameter the parameter, a root the
callers can name.

**What ends it** (`view_hit`), by what the view is of:

| The view is of | Ended by |
|---|---|
| a growable list | the list added to, removed from or replaced; what it is stored in replaced; a list it is inside of losing an element. As a pointer to an element (`HOLD_ELEMENT`) |
| the bytes of a String | the String, or what it is stored in, assigned (`s = t`, `s += t`): the text is given back |
| an array of fixed size, a bounded vector or a String stored in an element of a growable list (`Place.stored`) | that list added to, removed from or replaced, as a pointer to an element of it: the view points into its buffer. A String of 23 bytes or less is stored where it sits |
| a bounded vector whose elements own memory | the vector losing elements (`pop`, `remove`, `clear`) or replaced: the view is longer than the vector |
| any of them whose elements own memory, or a String | a list or a bounded vector on the way losing the element it is in |

Not ended: an element given another value where it sits (the view reads
the element that is there; the variable of a `for` loop over the view is
a copy of it, which the rule of #1538 holds); an array of fixed size
replaced where it sits; the list around a list the view is of growing.
An index is not compared, as everywhere in B3, and the length of a String
is not known: a String in an element that is assigned is taken to be on
the heap.

**Effects.** `effect_visit` now records the assignment of a String at a
global without an element step (`Effect.text`, an `inside` effect): only a
view of its bytes can mind, `element_change` needs an element step and
finds none, and `clash_add` leaves it out for every hold that is not a
view. No verdict of the rules before moves by it.

**A view the function was given.** A function that reads a view parameter
after it called something that changes a global has done nothing wrong by
itself. It has a clash (`Clash.view_of`, `Clash.owns`): "holds a view of
parameter `v` while `xs` is changed". The call that gives it a view of
`xs` is E0377 (`call_clashes`, which reads what the argument is a view
of: `view_source_hold` on the argument, also for the bytes of a String,
which `place_of` does not name). The same for a view the function takes
of a list it has through a `var` parameter or `self`. Returning the view
is a read.

The change may also be a statement of the function itself: `out.push(x)`
on a `var` parameter, `self.items.clear()`, `names = other` on a global,
with a view parameter read after it. E0370 cannot see that the two names
are one place; the caller can. So the flow asks `view_may_change` about
statements too, which asks `direct_change` with `probing` set (nothing is
reported, `probe_hit` says whether a hold was hit), and on the second
walk `direct_change_held` records the clash for the holds whose root is a
parameter, `self` or a global.

**A function the function was given** (`Clash.runs`). A function that
reads a view after it ran a parameter of function type (`f()`, or `f`
handed on to a callee that runs it) knows nothing about what `f` changes.
It has a clash "holds a view while it runs parameter `f`"; the call that
gives it a function by name is asked for that function's Effects
(`clash_runs`), a lambda written at the call or bound to a `val` gets the
hold where its body is walked (`runs_holds`), and a caller that hands on
its own parameter gets the clash in turn. A constructor call (`T(...)`)
now goes through `start_call` with the `init` as the function that runs,
so that a lambda or a function given to an `init` is compared as one
given to any call.

**An argument with no one name.** `var v = ys.view()`, `if c { v =
xs.view() }`, `show_later(v)`: `view_source_hold` has no place for `v`,
and the first walk, which places the clashes of a callee through its
arguments, passed the call over. The flow knows what `v` may be: it tells
`given(call, operand, origin)` for every view value an operand of a call
may be (`view_is_given`, kept when the operand has no name), and the
second walk places the callee's clashes on a view parameter once for each
of them (`call_clashes` and `runs_holds` with `view_pass`). A chain of
`val` slices is followed to its end (`view_origin_of` stopped after 32
steps, 15 slices).

**A view given to a function the function was given** (`Clash.gives`).
`func call_it(g: func(View[String]) -> Void, v: View[String]) { g(v) }`
reads nothing after anything: what happens to `v` is what `g` does. The
clash says "gives the view to parameter `g` as its argument 1"; the call
that names `g` (`call_it(show_later, xs.view())`) places the clashes
`show_later` has for that parameter as if it had been called there
(`clash_given`): one that changes a global is compared or handed on. A
clash of the given function that waits for a function in turn (`g(v,
grow)` inside `call_it`) was a known gap and is placed since #2376
(below).

What is under the view counts as well: a function that takes a view of a
list in an element of the view it is given (`v[0].list.view()`) has a
clash on a place under its parameter, which is placed under the list the
given view is of (`hold_under_view`), for a view given by name through a
function parameter and for an argument with no one name alike.

When what is given is a closure (`give(func(v: View[String]) { grow();
v[0] })`, with `give` calling its parameter with `xs.view()`), the view
parameter of the closure is that view: `lambda_view_params` notes it on
the first walk, and the flow, which knows a parameter by its declaration,
asks about the views it stands for and holds those (`lambda_views`); a
view the closure takes of a place under its parameter stands for that
place under each of them (`view_holds_of`).

A `val` bound to a function parameter is the parameter (`val h = g`,
`h(v)`): `fn_param_index`.

`call_may_clash` lets a call through that is given a function by name:
the callee may hold a view of a global by itself (`apply(grow)` with
`val v = xs.view()`, `f()`, `v[0]` in `apply`).

**The fixpoint in any order.** `clashes_of` repeats until the clashes of
a cycle no longer change, and compared the lists in order. A function
that calls itself with two parameters in each other's place
(`rec(b, a, n - 1)`) finds the same two clashes in the other order on
each pass, and the compiler did not come to rest, in any mode, on main
too for two `var` lists (`structural_clash_swapped_parameters`). The
comparison is of sets now.

**A closure beside a view.** `call(func() { grow() }, xs.view())` is
E0377 whatever `call` does with the two, as
`call(func() { xs.push(x) }, xs.view())` is E0370 on every build: the
view check takes an argument to be read when the call returns, after
the closures it was given beside it.

**`spare` and `free`.** `xs.spare(n)` makes room, which may move the
buffer, and `xs.free()` gives it back. Neither was a change of a list in
`is_change`, for any hold: under a loop or a pointer to an element the
pin stopped the program at run time ("list changed while ..."), and
nothing stops a view. Both are changes now (`free` also one that may end
an element), so a callee that does one under a `for` loop is E0377 where
it was an abort at run time.

**What it rejects in the repository.** Nothing that was accepted: over
the `.iron` files of `tests/` and `examples/` the only verdicts that
differ from the compiler before it, in the default mode, with
`--borrow-check=on` and with `strict`, are those of the new fixtures, and
no generated C differs.

**Cost.** The flow is run for a function that mentions a view, and each
event that may change a view marks it once: a function with `n` such
events and `m` views read after them costs about `n * m` for the second
walk and, for the set of marks, `n * n * m` comparisons. 30 views and 300
calls that are given a closure: 0.07 s against 0.05 s before; 60 views
and 2000 such calls: 19 s; a `var` view that may be one of 40 lists
given to 2000 calls beside a function: over two minutes (the marks of
one view are a list that is searched for each new one; a set of events
for each view value would make it linear).

**Rejected and not a read of freed memory.** `clear()` leaves the slots of
a growable list and of a bounded vector zeroed, so a view read after it
reads an element that is no longer in the list (an empty string), not
freed memory; `pop()` of the last element under a view that reads the
first; a String of 23 bytes or less in an element that is assigned. The
rule is the one E0370 has for a change that names the source ("resized,
reassigned") and B3 has for a pointer to an element, and does not ask
which element or how long.

Rejected and correct, by the same coarseness: elements are not told apart
(a view of `gs[0].items` and a callee that adds to `gs[1].items`); a read
of the length alone (`v.len()`) is a read; a view that is returned is
read by the `return`.

Evidence at the time of the change: 44 fixtures
`tests/compile_fail/borrow/view_read_by_*`, each of which
`tests/integration/borrow_view_read_memcheck.sh` builds without the hint
and runs under valgrind: 44 invalid reads or writes;
`borrow_accept/view_read_near_misses.iron` (21 near misses), accepted in
the three modes and clean with leak checking in a debug and a release
build; the area `viewread` of the generated test
(`prog_fuzz_borrow_viewread`), which draws what the view is of, how it is
held (`val`, a `var` assigned on a branch, a slice, a parameter, a loop),
what ends it, who does it (a function, a chain of two, a method, a
closure, a function given by name, an `init`) and four near misses, and
checks the verdict and, for a break, that the unchecked build reads freed
memory. Of seeds 1 to 300, 171 are breaks: main's compiler rejects 11 of
them (a loop over the view) and accepts 160. The `views` area no longer
has a known gap `view_callee`.

Not closed (`tests/integration/borrow_view_read_gaps/`, accepted with an
invalid read; the first three entries this list had, an interface method,
a function value read out of storage and a function given beside a view
or handed on by a bound closure, are closed by #2376, below):

- (the bytes and the spare room of a builder were not followed either:
  closed by #2344, "A StringBuilder is changed under a copy of its bytes
  or a view of its buffer");
- a callee without a body that does not say what it changes; a library
  stub, whose summary has no fact for a String that is assigned;
- a view of a list or a String reached through a view kept in a `var`
  that is assigned (`rows[i].items.view()` with `rows` such a `var`):
  `place_of` names a view by one source;
- a source more than `PLACE_MAX` steps deep (`a.b.c.d.e.f.g.h.items`): the
  place is cut, as for every hold (`deep_path`);
- a default build: the rule is the checker's, and nothing stops the
  program at run time.

### A view of a part of the variable of a loop over interface values (#2505)

The last entry of the list above ("a default build: the rule is the
checker's, and nothing stops the program at run time") had one family in
which the generated code itself made the hole. The variable of a `for`
loop over interface values is no value of its own for the round: once a
method has changed the element where it lies the variable is given the
element again (#2218, #2327), and a round that runs under a method of its
element reads the element itself (#2473). The variable of a loop over
objects is the bytes the round started with, kept by a copy or by pins
(#2287), so a view of a part of it points into what the round keeps. A
view of a `String` or of a list in the variable of a loop over interface
values (`x.tag.bytes()`, `x.pts.view()`) pointed into what the element
owned when the view was made, and the next change in place released it
under the view. A default build accepted the program and read freed
memory, whoever made the change: a statement of the method the round
runs under (`self.tag = s`, the program of the issue), another method of
the receiver, a function the round calls, a function value. With the
checker on each is E0377 (the clash of a call through an interface,
#2473, and the hold of a view, #2228).

**The keep** (`view_keep_note` in `hir_to_lir.c`). A call that makes a
view (its type is a view) and is given a `String` or a growable list
that is a place in the variable of such a round keeps what it is given
until the round ends:

    $view_keep(slot, value)        right before the call, on the value
                                   the call is given
    $view_unkeep(slot)             on every way out of the round

- The round a place belongs to (`view_keep_round_of`): the variable of a
  `for` loop whose element type is an interface (over a list, an array of
  fixed size, a bounded vector or a view), or a binding that views it (the
  binding of an arm of a type match, `let.type_view`; the binding of a
  pattern, `let.borrows`), read through fields, elements and
  conversions. A binding with a value of its own (`val y = x`) owns what
  a view of it points into, and has no keep.
- A view made of such a place is a part of the variable as well, and so
  is what is read out of it: a binding whose value is a view
  (`val v = x.names.view()`), or a view variable that is assigned one
  (`w = x.names.view()`), belongs to the round, and a view made of an
  element read through it has its own keep (`v[0].bytes()` retains the
  `String`, `g[0].view()` pins the inner list, `kv[0].tag.bytes()`).
  The pin of the outer list does not keep what its elements own: a
  method that assigns `names[0]` releases that `String` and leaves the
  list where it is.
- The variable of an inner loop over a part of the variable, or over
  such a view, belongs to the round too (`for k in x.kids`,
  `for s in x.names`, `for q in v`), unless the inner loop is itself a
  loop over interface values and has its own round.
- The call: a method of the runtime (`bytes`, `view`, `spare`), a
  function or a method that returns a view of its one `String` or list
  argument (E0369). The keep is on the value the call instruction is
  given (the one operand of that type), so it is the `String` the view
  points into also when a later operand, or the callee, replaces the
  place. A view of a view (a slice, a function that takes a view) makes
  no keep: the first view has one.
- The slot (`__view_keeps`, a number that holds a pointer) is a list the
  runtime hangs the keeps on (`iron_view_keep_string`,
  `iron_view_keep_list`, `iron_view_keeps_end` in `iron_heap_track.c`): a
  `String` is retained from a copy of its bytes, the buffer of a list is
  pinned (`iron_list_iter_pin`; the registry of the columns for a list of
  interface values). A `String` or buffer that is among the last 32
  kept is not kept again, so a view made over and over of the same text
  adds nothing; the search stops there, or a round that keeps a hundred
  thousand different texts while one view stays alive would walk them
  all for each (measured: 27 s, and 0.13 s with the bound). A retain and
  a pin count, and the end gives each one back. What a round keeps
  while some view of it is always alive grows with the number of
  different texts and buffers it makes views of (32 bytes each), and
  with every view once more than 32 are in rotation. The slot is given by its
  address (`call.self_by_addr`), or the value range of a slot that only
  ever stores 0 would narrow it.
- The slot is made where the first view of the round is lowered
  (`view_round_begin`): it is emptied once when the function is entered
  (every way out of a round leaves it empty), and the ways out of the
  round that were lowered before that view get their end then. A round
  that makes no such view has no slot, no end and no value number taken:
  its function is the code it was before.
- A keep that cannot be placed (the lowered expression is no call, or
  the call has not exactly one such operand) is written with one operand
  and the emitter fails the build (`view of a for variable without its
  keep`): a keep that silently does nothing is a read of freed memory.

So a view of a `String` that is read after the `String` was replaced
reads the text it was made of, and the variable reads what the method
left. A list that is replaced, or grows out of its buffer, under a view
made in the round stops the program at the pin, as it does under the
variable of a loop over objects.

**Where the keep ends early** (`view_keep_offer`, `view_keeps_settle`).
A pin that lasted to the end of the round would stop programs every mode
accepts: `val v = x.pts.view()`, `sum(v)`, then a call that grows the
list. After each statement of a block of the round an end is offered
(`$view_unkeep(slot, slot)`), and `iron_lir_prune_view_keeps` takes out
the offers under which a view of the round may still be read. A view is
a value of the function or the value of a slot of view type and nothing
else (E0369: no field, element, payload, optional or closure holds one,
and none is read after the round of the variable it is a view of), so
the pass finds them from the instructions: the result of the call a keep
was written for, a slot it is stored in and what is loaded from it, and
the result, of view type, of an instruction given one of these. An offer
is under such a value when a use of it is reached from the offer without
passing the instruction that makes it (for a slot: a load, without
passing a store). A view stored anywhere but in a slot, or a slot whose
address is given away, takes out every offer of the round. An end is
also offered where a block starts (a branch that reads no view any more
starts with none kept: `if v[0] > 9 { println(v[1]) } else { grow() }`),
and the ends offered in the arms of a match whose subject may be read
out of a view (the bindings of its patterns may point into the subject)
are of the kind offered inside an expression, below, unless the subject
is a number or a `Bool`.

**Ends inside an expression.** A view that is read in a condition, in
the subject of a match or in one operand of a statement would otherwise
be kept while the rest of the statement runs, and
`if sum(x.pts.view()) > 0 { grow() }`, `match x.pts.view().len() { ... }`
and `println("{sum(x.pts.view()) + grows()}")`, which every mode
accepts, would stop. So an end is offered (`$view_unkeep(slot, slot,
slot)`) after each call, method or element read that is given a view and
gives something else (`view_keep_reads_view`), and after each field,
element or call made of what that gave (`v[0].pts[0]`). Such an offer is
held to more than one after a statement, because an operand read out of
the view may be waiting for its operation: beside the views, the pass
follows what an instruction that is no call of a function of the program
gives when it is given a view or such a value and is no number, `Bool`
or `String` (an object read out of the view, a part of it, the slot it
waits in), and takes the offer out when one of those is used after it.
A `String` read out of a view is its own owner before anything else
runs, as one read out of a list is, and a function of the program
returns what it owns, a view excepted.

**What it costs.** A round that makes no such view has no slot
(`iron_lir_prune_view_keeps`), and neither has one in which nothing may
change a place that is not a local of the function, by the question the
hold of the round is asked (`iron_lir_instr_changes_shared`;
`quiet_no_change.iron`). Where the keep stays, a round pays one test of
the slot at each end that stayed, and each view that is made one call
that walks the keeps of the round and, for a `String` or a buffer it
does not hold yet, an allocation.

**Not a change of what is accepted.** No verdict of `check` moves in any
mode: the analyzer is not touched.

**Not closed** (each reads freed memory in a default build before and
after, and is E0377 with the checker on):

- a function that returns a view of an element of its list or view
  argument (`func first(l: [String]) -> View[UInt8] { return l[0].bytes() }`
  given `x.names`): the keep pins the list, and the element is replaced
  (#2547); the same for a function that makes such a view of its view
  parameter and reads it after a change, without returning it: the
  function has no round;
- `x.sb.bytes()` of a `StringBuilder` in the variable (#2883);
- a `String` short enough to lie in the object itself is not on the
  heap: its view reads the bytes of the element, and shows the new text
  after an assignment (no memory error).

An inner loop over an array of fixed size or a bounded vector in the
variable (`for s in x.pair`) reads a copy of the array that owns
nothing, with or without a view: another cause (#2857).

Evidence: `tests/integration/for_round_iface_view/` (20 programs) in
four builds under valgrind with leak checking, by
`for_round_iface_view_memcheck.sh`: the `kept_*` programs read the text
their views were made of; `runs_list_view_read_before_change` and
`runs_view_read_in_condition` are accepted in the three modes and are
not stopped; `quiet_no_change` has no keep in its C.
`for_round_iface_view_stops/` (8 programs, each an invalid read before)
stop at the pin. `for_round_iface_view/matrix.py` writes 288 programs
(the layout of the implementor by the part, the route of the change, how
the variable is narrowed, the change, and whether the view is read after
it): with the compiler before, the 144 whose view is read after the
change read freed memory; now 192 run to their end and 96 stop at the
pin, in a default, a `--release`, a `--debug` and a `--no-optimize`
build (`test_for_round_iface_view_matrix` runs the default build).

### A view of a part of an element of a view that has no one name (#2721)

`r[0].bytes()` and `r[0].tags.view()` are views of storage inside an
element of what `r` is a view of. Their hold is a place (`view_hold`), and
`place_of` builds the place by walking back through `r` with
`view_origin`. A `var` view that is assigned has no origin there: it is a
view of one list or another. So the walk gave up, the view of the part had
no hold, and

```
var r = xs.view()
r = xs.view()
val b = r[0].bytes()
setx()               // xs[0] = name(77)
println("{b[0]}")
```

was accepted with `strict` and read the text `setx` had given back. The
`var` itself was held all along (#2228): the flow of `view_check.c` keeps,
for each view binding, the values it may hold at each point, each with
the expression that made it. What was missing is the step from those to
the element.

**The flow says what the view is where an element is named.**
`Iron_ViewLive.element(at, origin)` is told, for `m[i]` with `m` a view
and for a `for` loop over a view, where each value the view may hold at
that point was made. (The flow already made `m[i]` a value of its own
when a view is taken under it, `collect_projection`; for this reader it
does the same for the iterable of a loop over a list reached through a
view, `for s in r[0].subs`.) The pairs of a node are complete when the
flow has settled, and its last pass, the only one that tells `live` and
`given`, comes after that.

**The hold is built under each of them** (`view_holds_named`, when
`view_hold` has no hold, or one rooted at the variable of a loop that
`loop_variable_place` could not place). `named_places` walks the
expression the view is taken of as `place_of` does, with the same steps
and the same refusals (a field of an object stored in place, an element
of a list or an array, at most `PLACE_MAX` steps), and where `place_of`
asks `view_origin` it takes `element_places`: an element of the place of
every hold of every origin the flow named, which are asked for in the
same way (`view_holds_of`), so a view of a list inside an element of a
`var` view (`val t = r[0].subs.view()`, then `t[0].label.bytes()`) and a
view parameter of a lambda are followed through. The type of what the
view is taken of then makes the hold as it does for a place `place_of`
names (`view_hold_by_type`). A view that has one name is not touched:
its hold is the one `view_hold` made before.

A `var` that is assigned a view of a part of its own element
(`r = r[0].subs.view()` in a loop, a cursor that goes down a tree) has
origins that name themselves. The places of the elements are a table of
the function (`Structural.element_places`), filled until nothing is
added; a round adds a step to a place, which has at most `PLACE_MAX`. So
the view is held at every depth a place can have
(`view_read_by_var_view_cursor`), and deeper it is the known gap of
`borrow_view_read_gaps/deep_path.iron`, as for a path that is written
out.

**Cost.** Such a cursor over an object with `k` lists of its own type
stands for about `k * k * k` places, and the flow asks about every view
value at every event on every pass. In a function where the flow named
an element, the answer for an event and an origin is kept
(`Structural.may_change`), and `live` and `given` are taken once for a
pair, until the flow names another view (`view_element` drops what was
kept). A function without such an element takes none of these paths. A
cursor over 3, 4, 5 and 6 lists in one loop: 0.07, 0.19, 1.3 and 6.7 s
against 0.10, 0.16, 1.2 and 6.9 s for the compiler before, which held
nothing there (wall clock on a shared machine; the flow's own set of
marks is the cost, #2366); without the kept answers the last two took 26
s and over two minutes.

A view parameter that the `var` copies is a root the callers name: the
function has a clash, and the call that gives it a view of a list the
function changes is the E0377 (`view_read_by_var_view_param_*`).

**The variable of a loop.** `for e in r { val w = e.items.view() ... }`
is held in the same way, under each view `r` may be, as it is under a
`val` view and under a loop over the list itself. The compiled code keeps
the variable for the round (#2287), so such a program built without the
rule reads no freed memory: a String of the variable is read in the copy
the round holds, and a list of it that moves stops the program at the pin
(`view_of_loop_variable_var_view_*`, which the memcheck test holds to
exactly that).

**Not closed here:** a `var` view that a callee assigns through a `var`
parameter, which the flow takes for the view it was before the call
(#2696). (An element replaced under a loop over a `var` view where the
loop variable itself is read is rejected since #2427.)

### A view against an interface, a stored function value and a function given beside it (#2376)

The rule of #2228 compared a view with the Effects of the function a
call names. Three ways a callee changes what a view reads named no such
function and were accepted, each with a read of freed memory:

- **a method called through an interface.** `target_of` gives the
  signature, whose Effects are the union of the implementations' and were
  read only for a loop (the "may" fact of #1650);
- **a function value read out of storage** (a field, a list element, a
  `var`, a global, the result of a call, a parameter of a lambda): no
  function at all;
- **a function given beside the view** (`g(v, grow)` inside a function
  that was given `g`, and `val h = func() { apply(f) }`, `h()`): the clash
  waits for a function only the function around it knows.

**Routed effects.** Every function has a second Effect list, `routed`
(`EffectSlot.routed`, `routed_of`): what it changes through a call of an
interface method (`signature_routed`: the Effects and the routed Effects
of every implementation, with the roots of the parameters mapped to the
signature's) and through a function it gives, by name or as a lambda, to
a function value or to a callee that hands it to one
(`value_call_effects`, `listed_run_effects`; the write list of the
operand rule says which parameters a callee runs, `param_run_listed`).
The list is part of the fixpoint and of the hash of the summaries. It is
read for a hold of kind `HOLD_VIEW` (`routed_changes`, in
`call_restructures` and `function_value_restructures`): a loop keeps
the answer it had, which for these calls is the pin at run time. A view
has no pin, so here the "may" fact rejects. One kind of routed Effect is
read for every hold: one made through a writable view (below).

**A change made through a writable view, by code that has no body here
(#2725).** An element assigned through a `ViewMut` parameter is an
Effect rooted at that parameter (`effect_root` takes a view parameter),
and `place_of` names a view by what it is a view of, so
`setv(ys.view_mut())` under `for s in ys` was E0377 since #2204 for a
function the code names. The write lists of the operand rule hold no
such change: a view is a parameter passed by value or a local, which
`place_write` leaves out. So the rule of the loop variable, which reads
the implementations of an interface method one at a time from those
lists (`callee_changes`, `g_loop_walk`), saw none of them, and the routed
list, which has them, was read for views alone. Two routes had no
reader:

- **a method called through an interface** (`w.wr(ys.view_mut())`; a
  function that hands its view parameter to one; a function or an
  implementation that is given the list itself and makes the view,
  `help(w, ys)` with `w.wr(xs.view_mut())` in `help`). Every Effect
  that is made through a view is marked (`Effect.viewed`): the
  assignment of `m[i]` or of a part of it with `m` a view
  (`through_view`); with `var m: ViewMut[T]`, a list inside `m[i]` that
  is added to, taken or built, and what a method of `m[i]` or a function
  with a `var` parameter given `m[i]` changes of it (`bring_effects`
  marks what the callee changes of a receiver or an argument that is a
  view or is reached through one, `given_through_view`). The mark stays
  on the Effect as the callers place it. `routed_changes` compares a routed Effect that has the mark
  with every hold in force, loops and lent elements included, and lists
  it as a clash as `call_restructures` does for a named callee: the
  verdict is the one of the same change made by a function the code
  names. `block_changes` does the same for a `drop` or `copy` block, with
  the imprecision it has for a block that calls a function by name: the
  block of a type counts wherever a value may end, whether or not a value
  of that type can be there (#2742).
  Nothing else of the routed list is read for a loop.
- **a function value** (`fh.f(ys.view_mut())`, `fs[0](...)`, a function
  parameter: `value_call_in`; a function field of an object behind a
  `shared` handle or a pointer: `field_value_call`). There is no body
  and no Effect. A writable view given to one is taken to have its
  elements assigned (`given_view_elements`): the walk that lists Effects
  adds the assignment of an element of what the argument is a view of
  (`given_view_effects`, through `assign_effect`, so an element that owns
  nothing adds none; marked `viewed`), which reaches the callers by name
  and, through the routed list, the callers through an interface; the
  function that makes the call compares it with its holds
  (`given_view_changes`) and reports "cannot give a writable view of
  `ys` to a function value while ...". That the function behind the
  value only reads is not known and is not asked: a function parameter
  included, since the list the view is of may be a local no caller can
  name. So `apply(show, ys.view_mut())`, with `apply` calling its
  function parameter with its view parameter, is rejected under a loop
  over `ys` although `show` only reads (#2739). A `View` gives no way to
  write.

Not followed, on any route, the named one included: a view the function
cannot name (the result of a lambda bound to a `val`; a place of more than
`PLACE_MAX` steps or behind a `shared` handle kept in a field), and a
lambda bound to a `val` that is given the view as its parameter (#2696).
The matrix is `tests/integration/view_mut_given/matrix.py`
(`test_view_mut_given_matrix`): 521 cells, 441 of them rejected, of
which main accepted 384. Built without the rule, 130 of the 441 read
freed memory: every one whose elements hold an interface value and whose
loop is over a view (a loop over the list or the array itself keeps the
element, #2326 and #2136), by every route, the named one included. What
a loop over a view keeps of such an element is #2759.

**Clashes through an interface.** `signature_clashes` keeps the clashes
of the implementations that wait for a function (`Clash.runs`), mapped to
the parameter of the signature, so `s.each(grow)` with an implementation
that holds a view of a global while it runs what it is given is compared
where `grow` is named.

**A call of a function value** (`start_call`, the second walk). The views
that are live across `f(...)`, and those given to it, are held against
what is beside them: a lambda (its body is walked under the holds), a
function named there (`function_changes_held`), a parameter of the
function around the call (a clash that waits for it, `Clash.runs`), and
anything else, which is a function value of an origin the code does not
show.

**A call written in a lambda that runs during a call** (`views_held_at`).
The views held around such a lambda are in `c->holds`, given by the call
that runs it: the views the function reads after that call, and the views
its callee reads after it ran the lambda (`runs_holds`, placed in the
first walk). The flow tells the views that are live at a node
(`views_live_at`) only inside a lambda given to a function whose body is
read, and knows nothing of a view a callee holds. So a call of a function
the function was given (`apply(func() { f() })` with `apply` holding the
view; `ns.map(func(x) { f() ... })` and `e.go(func() { f() })` through an
interface with the view held in the function itself), and a call of a
function value that is given functions (`apply(func() { g(grow) })`),
were compared with nothing and no clash waited for `f`. Both now read the
views of `c->holds` above the barrier beside those of the flow, in either
walk.

**A function value of an origin the code does not show**
(`unknown_held`, `RUNS_UNKNOWN`). What it changes is not known, so it is
taken to change what such a function can reach (`unknown_reaches`): a
global, a place behind a handle or a `shared` list, and a local that a
lambda captured or whose address was taken (`local_is_shared`). Not a
local nothing else refers to, and not an array of fixed size or a bounded
vector of elements that own nothing outside every list, which no change
ends. For a view of a place under `self`, a `var` parameter or a view
parameter the function is accepted and gets a clash whose `runs` is
`RUNS_UNKNOWN`, placed at each call (`clash_placed`, `clash_given`,
`unknown_behind_handle` for a receiver or an argument that is a handle
read out of a field): the caller knows whether what it gives is a global,
behind a handle or shared. The same for a `drop` or `copy` block that
runs one (`block_changes`), and for a function parameter that a lambda
which runs later runs or hands on (`later_runs_given`): no caller is
asked what the function changes when that lambda runs. A lambda bound to
a `val` and only ever called by that name (`lambda_called_only`) runs
where it is called and nowhere else: its body is read there (`run_bound`),
where the callers are asked, so `val h = func() { apply(f) }`, `h()` with
a harmless `f` is accepted. Called in a lambda that runs later
(`return Hooks(func() { h() })`), the body is read there as well, and
there no caller is asked. A parameter of a lambda that the lambda hands
to a callee which waits for a function (`val h = func(g: func() -> Void)
{ apply(g) }`) is a function value of an origin the code does not show:
no call names what a lambda is given (`clash_runs`).

This is wider than the rule for a loop (#2289), which leaves a list
behind `self`, a `var` parameter or a handle to the compiled code that
keeps the loop variable: nothing keeps what a view reads, so the
alternative for a view is a read of freed memory. It rejects programs
that run clean (a hook that changes nothing), as the "may" fact of an
interface does for a loop.

**A view made in a loop header** (`for x in xs.view()`, `.view_mut()`,
`.view_mut().as_view()` over a growable list whose elements are no
interface values, `header_view_of_list`) is the loop over the list
(#2357): it pins the list and its variable is kept as that loop's is. A
function value of an origin the code does not show is held against it as
against the loop over the list, not as against a view: the program is
accepted and stops at the pin (`for_view_list_*_by_function_value_panics`).
A slice of such a view made there too, with bounds that only read, is
that loop from the one bound to the other and is held the same way
(#2357, `iron_for_header_slice`). Any other slice, a binding, a bounded
vector, an array of fixed size and a `heap`
list are read as views and are held as views. The rule for the variable
of a loop (`note_loop` in `borrow_operands.c`, #1538) did not know such
a loop: `for w in ws.view()` over a global with a function value read
out of storage in its body was accepted where `for w in ws` is E0377
("`w` is an element of `ws` as it sits there"), and read a part of the
element the function value had given back when the round keeps nothing
of it: the builder of an element
(`for_element_by_builder_interface_header_view`, the gap
`view_loop_holds_builder` of #2344), and until #2326 was closed an
interface value in it. `header_view_list` names the list for it, so the
two loops get one verdict (`for_element_by_function_value_header_view`,
`..._holds_interface`, which both run clean when built without the
rule, as the same loops over the list do).

**A loop over any other view** (#2414). The loop over a view that is not
the loop over a list (a view of a bounded vector or of an array of fixed
size, a slice that is not that loop, a view bound to a `val` or to a
`var` that is given one view, the result of a function that hands its
view on) had no hold in
`note_loop` either: its iterable is not an array. The structural rule
names such a view by its source (`view_origin`, #2204), which is why the
same change made by a function called by name was E0377; made by a
method called through an interface, or by a function value read out of
storage, it was accepted, and where the element holds an interface value
or a builder, of which a round over a view kept nothing (#2357, #2539;
the interface value is kept since #2759),
the variable read freed memory. `note_loop` now names the view as the
structural rule does (`iron_borrow_view_origin`) and holds the element of
the source for the round. Two things differ from the loop over the source
itself:

- nothing is pinned for a view, of a growable list either, so the hold is
  `round_unpinned`: a change of the source, or of a place around it, that
  may release what it holds ends the element (one that only adds does
  not: what a list that grows under a view does to the next round is the
  affair of the hold of the view, above);
- a view walks no copy, so the hold is not `round_copied`: each round
  reads the element where it is, and an element that is replaced after
  the round has read its variable for the last time is read as it is now
  by the next round. `for s in arr.view() { use(s); c.go() }` with `go`
  replacing `arr[1]` is accepted and runs clean, where `for s in arr`,
  which reads the bytes it copied when it started, is E0377 (#2288).

A view bound in a round of an outer loop (`for g in gs { val v =
g.names.view()`, then `for s in v`) was read as a view of the outer
variable, the copy of `gs[..]`, and a growable list stored in an element
is not in that copy: `s` had no hold against `gs[0].names[0] = x`.
`note_for` now gives such a loop the hold of its own element
(`gs[..].names[..]`), and each of its rounds still reads `v` as a view
under the outer loop (`ViewMatch.over`).

A view parameter, and a view the structural rule does not follow (a `var`
that is given a second view, a view chosen by an `if` or a `match`, the
result of a function value), have no hold here, as before. A loop over a
view parameter in a function that calls through an interface is not held
against what the implementations change: no clash is placed for it
(#2726). A `ViewMut` of the list given to an interface method or to a
function value is not a change of the elements for this rule, for a loop
over the list either (#2725).

What it leaves: a function value is not followed to a list behind `self`,
a `var` parameter, a pointer or a handle (#2289), under a view as under
the list. The loop over the list is covered by what the round keeps; the
round over a view of an array of fixed size keeps a String, a list and an
object with a `drop` block (it stops), an interface value (#2759:
`borrow_for_element_gaps/view_fixed_function_value_holds_interface` is
accepted and runs clean), and the buffer of a builder by a pin (#2539:
`view_fixed_function_value_holds_builder` is accepted and stops where
the builder would move it). A view of a bounded vector or of a list bound
to a `val` in that position is E0377 by the hold of the view, at the call
that names the receiver.

`tests/integration/for_view_route/matrix.py` writes the shapes (the kind
of list, where it is, how the loop names the view, the route, the change,
before or after the read, the kind of element: 24,876 programs over
views) and holds each to: E0377 where the element is changed before the
read through an interface, or through a function value when the list is
not behind `self`; no memory error in any program that is accepted,
but for the cells named with their issue. `test_for_view_route_matrix`
runs one program in twenty-three.

**Messages.** A method called through an interface is named with it
(`Step.run`, `callee_text`). The unknown function value says "cannot run
a function value, which may change `xs`, while a view of it is in use",
and at a call of a function that holds the view, "cannot call `Store.run`
here: it runs a function value, which may change `store.xs`, while a view
of `store.xs` that it holds is in use".

**Tests.** `tests/compile_fail/borrow/view_read_by_*.iron`: 43 new
fixtures, of which six were pinned gaps
(`borrow_view_read_gaps/interface_method`, `function_value`,
`function_given_a_function`, `bound_closure_hands_function` and
`borrow_for_element_gaps/view_bound_list_grows`,
`view_slice_holds_interface`); `borrow_view_read_memcheck.sh` checks that
each is E0377 in the three modes and reads freed memory when built without
the rule. `borrow_accept/view_route_near_misses.iron` is accepted in the
three modes and runs clean. `borrow_for_element_stops/view_read_after_change`
and `view_kept_past_round`, which stop at a pin, are rejected with the
checker and stay as fixtures of the default build. The generated area
`viewroute` (`prog_fuzz_borrow_viewroute`, seeds 1 to 300) draws the
shapes of `viewread` by thirteen routes (`iface`, `iface_callee`,
`iface_outer`, `fnfield`, `fnelem`, `fnvar`, `fn_callee`, `fn_named`,
`field_view`, `value_named`, `value_lambda`, `given_fn`, `bound`).

Not closed (each accepted with an invalid read before this change too):

- (closed by #2570, below: a function value whose function holds a view
  while it runs the function it is given);
- a `shared` handle that a callee reads out of a field of what it was
  given (an implementation that keeps a handle to the list the view is
  of): the clash is on a place the caller cannot name (#2565; closed by
  the rule for a handle that has no name, below);
- a `drop` block that holds a view of its receiver while it calls
  something that changes the global that is being replaced
  (`borrow_view_read_gaps/drop_block_holds_view`, #2566).

Found by the probes of this change and not pinned by a fixture, each
accepted before it too: an assignment to an interface, enum or optional
place whose `drop` block changes the list (#2614); a view kept as the
payload of an enum (#2615, which has the options); a call in the
initializer of a global, which no rule of B3 walked (#2608; walked since
#2639, below).

Rejected though it runs clean, beyond the "may" facts above: a lambda
bound to a `val` that runs its own function parameter while it holds a
view (`val show = func(v: View[String], h: func() -> Void) { h() ... }`,
`show(xs.view(), nop)`): a parameter of a lambda is a function value of
an origin the code does not show (#2567).

### A view behind a `shared` handle that has no name (#2646)

A place is a binding and a path, and every comparison of the rule is
between places with one root. A `shared` handle that is no binding (read
out of a field `lib.b`, an element `books[0]`, the result of a call
`pick()`) gave no place: `place_of` refuses a path that crosses one, and
`effect_place` refuses a receiver or an argument that is one. So

- what a function changes behind such a handle was no Effect
  (`func chg() { lib.b.more() }` changed nothing, and neither did
  `lib.b.items = []` or `lib.b.items.push(x)` but for the `ROOT_SHARED`
  fact of a `shared [T]`);
- a view a method holds of a list of its receiver was placed nowhere when
  the receiver was such a handle (`clash_hold` failed), whatever the
  method ran meanwhile.

A loop over such a list is guarded by its pin at run time, which is why
the rule for loops leaves these names alone (manual 6.9.12). A view pins
nothing. With calls by name alone
(`view_read_by_handle_method_calls_by_name`) the view was read in the
buffer the list had left.

**The place.** For a view, and for nothing else, such a place is named by
the type of the object behind the handle nearest to it and the path from
there (`Place.behind`, `behind_of`): `lib.b.items` is `items` of some
`Book`, `reg.o.inner.items` is `inner.items` of some `Outer`, and
`l.lines` with `lines` a `shared [T]` is `items` of that list object. An
Effect has the root `ROOT_BEHIND` and the type (`Effect.behind`), a clash
may hold or change such a place, and both are placed without arguments
(`effect_lands`). `effect_behind` makes one of an Effect under the
receiver or a parameter when the call gives a handle without a name for
it.

**One object.** Two places with two roots are compared as one when both
roots are `shared` handles to one type and they may be to one object
(`one_object`, `place_onto`, read in `view_hit` and where a clash is
placed, `one_root`):

| handle (`handle_known`) | may be the object of |
|---|---|
| no name (`Place.behind`) | every handle of the type but a private one |
| a `var`, a `val` bound to a field, an element, the result of a call or a handle that is not followed, the parameter of a lambda, the variable of a loop, the binding of a pattern | the same |
| a parameter of the function that is no `var` | a handle without a name or of the kind above; another parameter and a global are a clash for the callers, as before |
| a `var` parameter of the function, where two places are compared (`handle_now`) | as a handle without a name: it is the caller's variable, and the function, a callee it gives it to or one that writes the variable by name may point it at any object (`view_read_by_handle_var_parameter_*`) |
| a `val` bound to a `shared T(...)` written there (fresh) | a handle without a name or of the second kind; not a parameter and not another such `val` |
| such a `val` of the function that is only ever the object of a field or of a method call that returns no handle (private, `binding_escapes`; `b.copy()` and `b.weak()` give a second handle and are a use that gives it away) | nothing: no other handle to the object exists |

The receiver of a method and a `var` parameter are the object itself:
whether it is behind a handle the call knows, so a view of `self.items`
against a change behind a handle without a name is a clash of the method
(`note_clashes`, `clash_add`), placed at each call. A receiver that is no
`shared` object (`var k = Book()`, `k.flush(chg)`) is placed under the
local and is compared with nothing behind a handle.

**Where the Effects are kept.** In the routed list (`EffectSlot.routed`),
which only a held view reads (#2376): no loop and no element hold sees
them, and a `ROOT_BEHIND` side of a clash is kept for `HOLD_VIEW` alone
(`clash_add`, `clash_hold`). The corpus comparison shows no verdict but
those of the new fixtures changed.

**A view written as an argument.** `show(l.b.items.view(), f)` is no
E0370 (the view is not bound to a name), and the callee reads it after it
ran `f`: the hold of such an argument is the place behind the handle
(`view_argument_hold`, in `clash_hold` and `view_hold`), so it is held as
a view of `x.items` is. The older fact of a `shared` list, "some shared
list of this element type" (`ROOT_SHARED`), is not read for a hold behind
a handle without a name (`shared_held`): the Effect behind the handle
says which object type and which field, and the element type alone would
reject a change of another field or of another type.

**`drop` and `copy` blocks.** What a block changes behind a handle
without a name is compared with the views in force where the value ends,
is replaced or is copied (`block_changes`), and is a clash of the function
when the view is of what it was given (a method that holds a view of
`self.items` while a value whose `drop` block reaches the list through a
field of a global ends: `view_read_by_handle_drop_block`). A block that
changes under the name of a global handle is compared the same way: the
place it changes carries the type of the object the global is to
(`global_object`, `view_read_by_handle_drop_block_named_global`).

**A function that is run with arguments nobody sees** (given by name to a
callee or to a function value): what it changes behind a `shared` handle
parameter is some object of that type (`value_effect`, in
`named_function_effects`, `value_call_effects`, `listed_run_effects`,
`function_changes_held` and `function_value_restructures`).
`hold(chgb)` with `func chgb(b: shared Book) { b.more() }` and a holder
that runs `f(gb)` under a view of `gb.items` is E0377 at `hold(chgb)`.

**A handle the function made and gave away.** A view held behind a fresh
`val` while a function the function was given runs is a clash whose hold
is some object of the type (`hold_effect`): the callers cannot name the
local, and the function they give may have been given the handle
(`x.flush(func() { f(x) })`) or reach a place the handle was stored in.

**Messages.** The change is written as a place under the root of the view
and says `may`: "cannot call `Book.more`, which may add to or remove from
`x.items` through `l.b`, while a view of it is in use", "... through
another `shared` handle" when the other handle is known by its type
alone, and "`items` of a `shared Book`" for a place that has no
expression here (an Effect of a callee).

**Rejected though it runs clean** (the "may" of this rule): two handles
of one type of which one has no name and which hold two objects
(`glib.b.flush(func() { other.b.more() })`), and a fresh `val` that was
given away beside a change behind a handle without a name. Ways out: read
what is needed before the call, give the callee a view of a `copy()`, or
keep the object where it is used as a `val` that is not given away.

**Rejected by an older rule that now sees more.** A lambda that hands on
a function value it captured may run every `drop` and `copy` block of the
program (`iron_borrow_blocks_at`); a block that changes a list behind a
handle now changes "some object of the type", so
`show(l.b.items.view(), func() { runf(fh) })` is E0377 in a program with
a `drop` block that calls `self.b.more()`, as the same program with a
named global handle is on main.

**Not closed.** The handle itself pointed elsewhere, or removed from the
list that keeps it, by a callee while a view given as an argument is of a
list behind it (`show(reg.b.items.view(), func() { reg.reset() })`,
`show(gx.items.view(), chg)` with `chg` assigning the global `gx`): the
object ends under the view. It is accepted on main for a named global
handle too, has nothing to do with the name of the handle, and is its own
issue. A function value read out of storage that is given the
handle beside a function (#2645) and a function value given a function
(#2570) are the rule for function values, which inherits this one where
it compares by name. So is a function given by name that holds the view
behind its own handle parameter and is run as a value with the handles
(`apply2(two, x, l.b)` with `func two(a: shared Book, b: shared Book)
{ a.flush(func() { b.more() }) }`, `books.forEach(hold)`): the clash of
`two` is placed where `two` is called by name, and a call of a function
value has no callee to place it for (#2645). The object itself ending because its last handle is
pointed elsewhere while a view of it is held is the loan rule's
(`iron_borrow_call_releases`): an assignment of a handle behind a handle
without a name is no Effect here. A pointer (`*T`) read out of storage is
not a `shared` handle and is not followed.

**Tests.** `tests/compile_fail/borrow/view_read_by_handle_*.iron` (31
programs; `borrow_view_read_memcheck.sh` checks each is E0377 in the three
modes and reads freed memory when built without the rule; one was the gap
`handle_kept_by_implementation` of #2565),
`borrow_accept/view_handle_near_misses.iron` (a handle never given away,
an object that is not `shared`, another list, another type, an element
written in place, two fresh handles, a view of a list behind no handle),
`borrow_accept/view_handle_other_places.iron` (another field, a list of
the same element type behind a handle to another type, through an
interface and in a `drop` block), and the generated area `viewhandle`
(`prog_fuzz_borrow_viewhandle`, seeds 1 to 300): seven ways to reach the
handle on either side, eight routes for the change, three ways a function
that changes by name reaches the object, two changes and six near misses,
each program built and run under valgrind.

**A second handle whose origin is not a `val` copy (#2665).** The same
miss by another way: `place_of` gives a name made by `val b2 = b` the root
of `b`, but the result of a call (`same(b)`), a `var` that was assigned,
a name bound by a tuple pattern and the parameter of a lambda that is
called by name each had a root of their own, so a hold under one and a
change under the other were never compared, whichever of the two was the
holder's. Each is a handle of the second row of the table above and is
closed by this rule, with nothing of its own in the checker. Since #2677
a lambda that is called by name is read with the places it is run with,
so the three fixtures of a lambda parameter name the object itself
(`b.items`) rather than the handle it is reached through. Tests:
`tests/compile_fail/borrow/view_read_by_handle_origin_*.iron` (16
programs, in `borrow_view_read_memcheck.sh` with the others),
`borrow_accept/view_handle_origin_near_misses.iron` (another list, another
type, an element written in place, a change made after the call, a lambda
that only reads), and the generated area `vieworigin`
(`prog_fuzz_borrow_vieworigin`, seeds 1 to 300): seven origins of the
second handle, on the side of the view or of the change, three holders,
two changes, a local or a global object and four near misses. With the
compiler of main before the rule 163 of the 300 programs are accepted and
read freed memory under valgrind.

### A clash of a closure that runs later (#2667)

A clash of a function is noted where its walk compares a change with the
holds in force and the two have different roots the callers can name.
Code in a lambda that runs at a time the walk does not follow (one that is
returned, kept in a field, a list or a global, or given to a function that
keeps it; `Structural.later`) noted none: "no caller is asked". But such a
closure captured what the function had, and a `val` is captured by value,
so a `shared` handle parameter is the caller's object inside the closure
too. `mk(gb)` with

```
func mk(x: shared Book) -> func() -> Void {
    return func() { holdh(x, chg) }     -- holdh holds a view of x.items, chg adds to gb.items
}
```

was accepted in every mode, and the closure read the buffer the list had
left; `holdh(gb, chg)` in a function body is E0377. The clash of the
closure is found inside `mk`, where `x` and `gb` are two names, and the
call of the closure names neither.

**The rule.** A hold and a change of code that runs later, under two roots
that are each a global or a `shared` handle parameter of the function
that is no `var` (`later_root`, asked in `clash_add`), are a clash of the
function that wrote the code, as they would be in its own body
(`note_clashes`, `clash_placed`, `function_changes_held`, `clash_given`
and the probe of `changed` no longer stop at `later > 0`). It is placed at
each call of the function like any other clash, and handed on by a caller
that gives its own parameter: the call that gives one object for both
names is E0377, whether or not the closure is ever run. The holds of the
function around the closure are out of sight in it as before (the
barrier), so only what the closure itself holds while it itself changes
counts.

Not `self` and not a `var` parameter: a closure that outlives the call
has a copy of `self` (and may not capture one that owns a list, E0328)
and may not capture a `var` parameter (E0271). A clash that waits for a
function the function was given (`Clash.runs`) is still answered in the
closure as a function value of an origin the code does not show
(`later_runs_given`, #2376). A parameter of the lambda itself is no root
of the function; the rule for a handle of unknown origin answers for it
(#2646, #2665).

The rule is the one the manual states for a function body (6.9.7, "under
one name ... under another"); a loop in such a closure over a list behind
the parameter that changes the list behind the global is reported at the
same call (`structural_clash_later_closure_loop`), as the loop written in
the function is.

**Rejected though it runs clean.** A call that gives one object for both
names when the closure is never run, or is run only after a global `var`
handle was pointed at another object. The way out is the one of every
clash: give the closure what it needs by value, or make the change
before the view is taken or after it was read.

**Left to the rule for a handle of unknown origin (#2646).** A handle
the caller gives that becomes the global's object only after the closure
was made (a global `var` assigned between `mk(b)` and the call of the
closure): the two names are not one at the call, and a `var` handle is
compared in the closure with every handle of its type. The same for a
closure written in a lambda whose parameter it captures, and for a change
behind a handle read out of a field (`view_read_by_later_closure_*` do
not hold these; the area `viewhandle` holds the rule).

**Not closed here.** The function that writes the closure called through
a function value (`fs[0](gb)`), as the same function without a closure
(#2645).

**A closure given to a function value that runs it (#2698).** The same
code is "later" when the function gives its closure to a function value:
a function parameter (`q(c)`, `q(func() { x.both(y) })`), a method called
through an interface, a function value read out of storage. Nothing in
the function says when such a closure runs, and it does run during the
call when the caller gives a function that calls what it is given
(`hold(run, b, b)`). The rule above is what answers: the hold and the
change of the closure under two roots the callers can name are a clash of
the function, placed at its calls, whoever runs the closure. #2698 was
filed against a branch that did not have the rule yet; it adds no rule
and holds this route with tests. The cells, each rejected in the three
modes and each a read of freed memory in a build without the checker:

| the closure reaches what runs it | two handle parameters | a parameter and a global | the global and a parameter |
|---|---|---|---|
| bound to a `val`, given to a function parameter | `given_closure_bound` | `given_closure_global` | area `viewgiven` |
| written where it is given | `given_closure_at_call` (the caller's function hands it on) | area `viewgiven` | `given_closure_global_held` |
| given by a second closure that is given too | `given_closure_given_twice` | area `viewgiven` | area `viewgiven` |
| the function called by one that hands its parameters on | `given_closure_handed_on` | | |
| holding the view while it runs a second closure of the function | `given_closure_captures_closure` | area `viewgiven` | area `viewgiven` |
| a method called through an interface | `given_closure_interface` | area `viewgiven` | area `viewgiven` |
| a function value read out of a global into a `val` | `given_closure_stored_value` | area `viewgiven` | area `viewgiven` |
| run by a later entry of the function | | `given_closure_reentered` | |
| a parameter of the closure is the second handle | `given_closure_earlier_entry` (the rule for a handle of unknown origin, #2646, reported in the function that wrote the closure) | | |
| the function itself called through a function value (`app(hold, b)` with `h(run, b, b)` in `app`) | accepted, reads freed memory: #2666 | | |

(`tests/compile_fail/borrow/view_read_by_*`; eight of the eleven are
accepted by the compiler before the rule, the interface form, the earlier
entry and, with the checker on, the stored value were rejected by older
rules.) `borrow_accept/view_given_closure_near_misses.iron` holds what
stays accepted: two objects, another object than the global, another
list, a closure that reads, a change after the read, a handle of another
type, a function that never runs the closure given two objects. The
generated area `viewgiven` (`prog_fuzz_borrow_viewgiven`, seeds 1 to 300)
draws six ways to give the closure, three functions the caller gives,
three pairs of names, four holders, two changes and four near misses:
168 breaks, each E0377 and each a read of freed memory when built without
the checker, and 132 near misses that are accepted and run clean. The
compiler before the rule accepts 145 of the 168.

A closure whose own parameter is the second handle (`func(y: shared Book)
{ x.both(y) }`) is rejected where it is written, in the function that
wrote it, not at the callers: a program whose `main` alone carries
`//iron:borrow` is not told (the default mode checks the functions that
carry the hint).

**In the repository.** Over the `.iron` files of `tests/` and
`examples/` no verdict differs from main's but for the new fixtures.

**Tests.** `tests/compile_fail/borrow/view_read_by_later_closure_*.iron`
(9: returned, two parameters, kept in a field, the method called on the
parameter, handed on by a second function, the view behind the global,
kept in a global list, a closure in a closure, a `val` copy of the
parameter; `borrow_view_read_memcheck.sh` checks each is E0377 in the
three modes and reads freed memory when built without the rule),
`structural_clash_later_closure_loop`,
`borrow_accept/view_later_closure_near_misses.iron` (another object, two
objects for two parameters, another list, a closure that reads, a change
after the read, a handle of another type, a closure kept in a field), and
the generated area `viewlater` (`prog_fuzz_borrow_viewlater`, seeds 1 to
300): five ways to keep the closure, three pairs of names, three holders,
a closure or a named function that makes the change, two changes, four
near misses. With main's compiler 170 of the 300 programs are accepted
and read freed memory; with the rule the 170 are E0377 and the 130 near
misses are accepted and run clean.

### What the checker knows about a function value (#2696)

Fifteen reports of one day were one gap: a view that is reached, or whose
source is changed, through something that is called and is not a function
the call names. Each was closed, or was being closed, by a rule of its
own for its own shape. This section states once what B3 and the view
check know about a function value, where they know it from and what they
take for granted when they do not know; the rules of the members follow
from it, and one matrix test holds every shape.

**A function value is one of five things, by where the code that runs it
got it.**

| the value at the call | what is known | where from |
|---|---|---|
| a function the call names, or a local `val` bound once to one (`val f = wipe`) | everything its body does: the places it changes, the function parameters it calls and what it holds while it does, the clashes it hands to its callers | its summary (`Effects`, `calls`, `Clash`), made from its body |
| a lambda bound to a local `val` and called by that name, or a lambda called where it is written (`func() { ... }()`) | the same, and it runs here: its body is read at the call with the holds in force there (`run_bound`). A view parameter of it is the view the call gives it (`lambda_views`) | its body, read where it runs (`iron_borrow_called_lambda`) |
| a lambda written as an argument, or a function named as one | the same for its body; whether and when it runs is the callee's: its summary says which parameters it calls (`calls`) and what it holds meanwhile (`Clash.runs`). A method with no body to read (a list stage of the runtime: `forEach`, `map`, `filter`, `reduce`; a method called through an interface) runs it: the view check reads the lambda at the call (`E0370` for a change it makes under a view it reads afterwards), and a stage holds the list and the view it was given, which is the view parameter of the lambda or of the function beside it (`stage_lambda_view_params`, `clash_given`) | its body, and the summary of the callee |
| a parameter of the function | nothing here; the caller knows what it gave, so what the function holds while it runs the parameter is a clash handed to the caller (`Clash.runs`) | the call of the function |
| anything else: read out of a `var`, a field, an element or a global (a global `val` too, #2683), the result of a call, a parameter of a lambda, a parameter a closure kept for later | nothing | - |

A value of the last row is a function of an origin the code does not
show. **What is assumed of it:** it may change every place a function
can reach without being given it: a global, what is behind a `shared`
handle, a local that a closure captured (#2376). It changes no local
that nothing else refers to. And it is held to what every function is
held to, which is the next point.

**What any function may return, hold and change, whatever its origin.**
These are rules of every build, so they hold for a value whose function
is not known:

- *Return.* A view it returns comes from its one view, String or list
  parameter (`E0369`, `check_signature`; a lambda too, #2640). So the
  result of a call through any function value is a view of the one view,
  String or list argument, counted as the declaration counts when there
  is one, as the function type counts when there is none
  (`iron_borrow_view_result_sources`: a String given for a `String?`
  parameter is no source, #2681; the signature of an interface method is
  a declaration, and a function kept in a field has its type). It is a view of that argument or of something stored
  under it (`rows[0].view()`, `names[0].bytes()`), the second only when
  the type of the argument can hold what such a view is a view of
  (`iron_borrow_part_yields`: a `[String]` holds no list of Strings, so
  a `View[String]` of it is the list; a `Bytes` of it may be an
  element). A type that is not known, a handle, a map, an interface
  value, a pointer and a `nocopy` object are taken to hold one. What is
  behind a handle in the parameter is not the parameter's to lend: a
  returned view that borrows through one is `E0370`, as a bound one is.
- *Hold.* Nothing after it returned. A view cannot be stored or captured
  by a closure that is kept (`E0369`), so the only ways a view leaves a
  function are its result and a `var` view parameter. A `var` view
  parameter is assigned only a view that comes from a view, String or
  list parameter (`E0369`, `var_param_assign`, also when a call the
  function makes leaves it there), and a function value has no `var`
  parameter (`E0395`). A lambda does not assign a view variable of the
  function around it, nor give it to a `var` parameter (`E0369`,
  `check_outer_assigns`): a view of a local of the lambda, or of its
  parameter, would be read after the lambda returned.
- *Change.* What its body says, for the first four rows; everything it
  can reach, for the last.

**Where the knowledge comes from, in order.** The signature (types
alone: the source of a result, the `var` parameters, the candidates when
no body can be read). The body, read where it runs (a lambda this
function wrote; `callee_outs` reads the body of a callee once for which
parameter each `var` view parameter is assigned from). The summary (what
a named callee changes, calls and holds). Nothing: the assumption above.

**The members, by this statement.**

| member | what was missing | now | cells of the matrix |
|---|---|---|---|
| #2658 | a lambda called where it is written was a value of an origin not shown to some walks and a lambda "written and not run" to others | second row: `iron_borrow_called_lambda` everywhere a bound lambda is asked for (`bound_lambdas_at`, `bound_lambdas_run_by`, `view_hold_may_change`, `start_call`, `called_scan_visit`, the operand rule's `called_lambda`) | every source x `inplace` |
| #2682 | the result of a lambda or of a function value was a view of nothing | *Return*: `view_origin_of` names the result of any call | `call` x every route, and `view_read_by_lambda_result*` |
| #2681 | B3 counted the candidates by the arguments, E0369 by the parameters | *Return*: one count, by the parameters | `view_read_by_optional_*`, `view_read_by_interface_result_*` |
| #2695 | the result was taken for a view of the argument itself; a temporary given to such a call was not looked at | *Return*: "or of something under it" (`VIEW_OF_PART`, `Fact.part`); a call that returns a view of a temporary list or String is `E0370` (`check_call_source`) | `view_read_by_result_of_part*`, `view_call_of_temporary*` |
| #2651 | `reduce` has a declaration with no body, so its lambda was neither a parameter that is called nor a stage | third row: a stage holds the view it is given while its lambda runs (`is_stage_given_view`) | every source x `stage`, x `reduce` |
| #2690 | a view assigned to a `var` view parameter left the function unseen | *Hold*: `E0369` in the callee; at the call the variable is afterwards a view of what the callee assigns it from (`view_outs`), which must be borrowable (`E0370`) | every source x `var_param` |
| #2680 | a lambda assigned a view of its own local to a variable of the function around it | *Hold*: `E0369` | `view_lambda_assigns_outer_*`, `view_lambda_gives_outer_*` |

Each of the seven was accepted by a default build of main and read freed
memory there (valgrind, the reproductions of the issues): a view pins
nothing, so no run-time stop stood behind the checker for any of them.
#2680, #2690 and the temporary of #2695 are now errors of every build.
The others are `E0377`, an error with the checker; a default build that
does not ask for the checker builds them as before, as it builds every
other program that only B3 rejects.

**A `var` view parameter at the call.** After `next(cur, out)` the
variable given for a `var` view parameter is what it was, or a view of an
argument the body of the callee assigns it from. The body is read for
that the first time a call asks (`callee_outs`: the view check is run on
the callee with nothing reported, and each assignment to such a
parameter, and each call that is given one, says which parameters its
value is rooted at). So a cursor that is given a slice of itself beside a
list the callee adds to, or beside a temporary label, borrows nothing
new. A function that calls itself, or functions that call each other, are
read until a round finds nothing new: each body is read once when it is
first asked for, a call of a body that was asked for already is given
what the readings so far found, and when the first request returns every
body asked for meanwhile is read again, the last one asked for first,
until no reading adds a pair (`read_outs`; 64 rounds at most, and a group
that has not settled by then goes by the types). So a ring of n parsers
costs rounds times n readings; reading each body to its own fixpoint
inside the reading of its caller took a reading per path through the
ring (minutes for 26 functions that each call the next two,
`borrow_accept/view_var_parameter_cycle.iron`). What is found is kept for the program
(`ViewCtx.outs`; B3 hands the slot from one function to the next,
`Iron_ViewLive.memo`). Where no body is read (a method called through an
interface, whose implementors are not read even when the interface gives
the method a body; a generic function; a chain of more than 256 calls)
every view, String or list argument whose type can hold a source of the
view counts (`iron_borrow_view_source_in`). The callee is found for a
named function, a method, a method through a `shared` handle or an
interface, and an `init` (`callees_of`).

Giving a view variable for a `var` parameter assigns the variable and
changes no source: it is no longer "a change of the variable while a view
of it is in use", which rejected a helper that hands its own `var` cursor
to another helper (`E0370` on main). For B3 such a variable is no longer
bound once (`view_var_visit`), so a view it is given after the call is
held against what the flow says it may be, not against its initializer.
Not when the body of the callee is read and leaves in the parameter only
what it was given there or a slice of it (`cur = cur.slice(1, cur.len())`,
`iron_view_var_param_keeps`): the variable is then a view of what its
initializer names, and a loop over it or a view of an element read out
of it is held as on main (dropping that for every `var` parameter
accepted `adv(r)` followed by `for e in r { .. }` under a callee that
replaces the elements, which main rejects). A call through an interface asks
every method that implements the signature in this program, and the
variable stays bound once when each of them keeps it: what such a method
changes through a writable view (#2725) is placed at what the variable is
a view of, and a variable that is not followed has no such place
(`w.wr(m)` with `var m = ys.view_mut()` under a loop over `ys` was
accepted when the signature was asked, which has no body).

What a `var` view parameter holds when the function returns is the
caller's from then on, so the return reads it (`view_exit`): `set(cur, l)`
followed by `l.push(x)` in the callee is `E0370` there, on every build.
The loans rule leaves a `var` parameter of view type to the view check,
as it leaves a view that outlives its block: a view of a local assigned
to it is `E0369` and not also `E0376`.

**A place under a view that has no one value.** A view of a part of an
element of such a variable (`r[0].bytes()` after `set(r, xs)`) is held
under each view the flow says the variable may be, by the section on
#2721 above; the values a callee leaves in the variable are among them,
since the flow names them (`view_outs`).

**A part of an array stored where it sits.** The result of a call that
was given a view of a bounded vector or an array of fixed size is that
view or a view of something under it (`hold_part`). The hold of a part
is compared as a list's is, and a list keeps its buffer when the list it
sits in grows; an array stored in an element does not. So such a hold
keeps what it was made of (`Hold.whole`) and `view_hit` asks both: what
ends a view of the array, and what ends a view of something under it.
Without it `same(gs[0].xs.view())` with `xs: [Row; <=4]` was accepted
under a callee that adds to `gs`, where the view itself is rejected
(found by the matrix of #2414 when it met this change:
`view_read_by_result_of_part_of_bounded_in_element`).

**The order at a call.** What the arguments hold is read before the call
takes them (`view_outs_given`: a view written as an argument is a value of
the call alone), and it is added to the variables after the call's own
changes (`view_outs`, last in `view_expr`). So a callee that adds to its
list and then leaves a view of it leaves a good one, and the call is not
"a change of the list while the view it leaves is in use"; the other
order is `E0370` in the callee, at its return. An argument that is a
place under a view (`setb(b, r[0])`, `set(q, r[1].tags)`) is what the flow
says `r` is a view of with the path added (`collect_projection`), not the
variable `r`: a change of the list under `r` ends the view the callee
left.

**Cost.** A value is known by the argument it is a view of. A body with
many calls that are each given several views beside several lists holds
a value per call and argument in every variable, and each call copies
them from one variable to the next: 12 GB for a ring of 12 functions
with 8 views and 12 lists, 250 MB for 12 functions that do not call
back. Past 32 pairs in a body (`OUT_SITES_EXACT`) the first argument that
names a list or a String stands for the others (the place is the same;
only the line a diagnostic names for where the view was taken is the
first call's). For the other reader a value an event has reached is kept
behind the ones none has, which copies those: `insert_facts` copies them
once for all the values a call or a join adds. That ring is 24 MB and
16 s now, the others under 1.3 s
(`borrow_accept/view_var_parameter_many.iron`).

**Rejected though it runs clean.** A lambda that only advances a view
variable of the function around it (`cur = cur.slice(1, cur.len())` in a
lambda given to `forEach`): the rule is "a lambda does not assign such a
variable", not "does not assign it a view of its own". A view of a
global assigned to a `var` view parameter (as when it is returned). The
"may" facts of the last row of the table: a view read after a function
value of an origin not shown ran, when that value in fact changes
nothing (the near-miss column of `stored` and `returned` in the matrix).
A `var` view parameter of a method called through an interface that in
fact keeps a slice of itself, when a view, String or list argument of a
fitting type beside it is a temporary or is changed afterwards (a
tokenizer behind an interface with `var cur: Bytes, var out: [String]`
in a loop). A variable that a second call gives another view is still
held against what the first call left in it (the callee may assign on
one path only), and a `var` view parameter is read as given when the
call is made (`slide(w, prices)` at the top of a loop that adds to
`prices` at its end). A view of a global `val`, of a field of an object
parameter, of a narrowed optional parameter or of the variable of a loop
over a list parameter assigned to a `var` view parameter (as when it is
returned). A lambda given to `reduce` that gives an element of the list
its view parameter is a view of another value where it sits.

**Not closed here, each held by its issue.** A view held by a lambda in
the initializer of a global (B3 does not walk an initializer: #2639; the
cells `list`, `string` and `call` x `global_init` name it and fail when
it closes). A
temporary whose view is taken in the same expression is never released
(#2705). The members with a rule of their own keep it and are not
restated: a function value called through a list or a field with the
handle (#2645), a handle of an origin not shown (#2646, #2665, #2666),
a closure that runs later (#2667), a parameter of a lambda (#2570,
#2677).

**The matrix.** `tests/integration/borrow_view_matrix.py`
(`test_borrow_view_matrix`) writes a program for each cell: five ways the
view is made (a list, the bytes of a String, a map value, a field behind
a `shared` handle, the result of a call) by eight ways it is reached or
its source changed (a named function, a lambda called in place, a stored
function value, a returned lambda, a lambda in a global initializer,
`forEach`, `reduce`, a `var` view parameter), each as a break and as a
near miss: 80 cells. A cell is rejected in the three modes with the code
the table names (and, for `E0377`, reads freed memory when built without
the rule), or accepted in the three modes and clean under valgrind, or
names the open issue that holds it and fails when the issue closes. Today:
53 rejected, 24 accepted and clean, 3 held by #2639. With main's compiler
11 of the cells fail.

**Tests.** The matrix;
`tests/compile_fail/borrow/view_read_by_{lambda_called_in_place*,
lambda_in_place_given_view*, bound_lambda_given_view*, lambda_result*,
optional_*, interface_result_*, result_of_part*, reduce_*,
stage_lambda_captured*, var_view_parameter*}` (42; `borrow_view_read_memcheck.sh` checks each is
`E0377` in the three modes and reads freed memory when built without the
rule), `lent_to_lambda_called_in_place*` (2: the list is lent to the call,
and the run-time check stops the program built without the rule),
`for_element_by_callee_loop_immediate_lambda` (the former gap);
`tests/compile_fail/view_{var_parameter_*, lambda_assigns_outer_*,
lambda_gives_outer_*, call_of_temporary*,
optional_parameter_beside_source, stage_lambda_changes_captured_source*,
result_of_function_field_optional_beside, returned_through_handle}`
(26, errors of every build);
`borrow_accept/view_matrix_near_misses.iron` and
`view_var_parameter_near_misses.iron` (accepted in the three modes, clean
under valgrind in a debug and a release build); the generated area
`viewfn` (`prog_fuzz_borrow_viewfn`, seeds 1 to 300: the routes above by
two sources and three near misses; 155 breaks, each `E0377` and a read of
freed memory without the rule, and 145 near misses accepted and clean).
### A function given to a function value (#2570)

`k.h(grow)` with `func hand(g) { apply(g) }` behind `k.h` and `func
apply(f) { val v = xs.view(); f(); v[0] }`: no view is live at the call
and none is given beside `grow`. The view is inside the function behind
the value, which holds it while it runs what it is given. A clash that
waits for a function (`Clash.runs`) is placed where a call names the
function that has it, and a call through a function value names none.
Accepted before, with a read of freed memory, for the function value a
parameter (`func go(r) { r(grow) }`, `go(apply)`), a field, a list
element, a map value, the result of a call, a `var`, and with a lambda or
a function parameter in place of `grow`.

The decision on the issue (option A): exact where a caller names the
function, a "may" rule where the value is read out of storage.

**What is given** (`Given`, `givens_of`): a function by name
(`GIVEN_FN`), a parameter of the function around the call
(`GIVEN_PARAM`), a function value of an origin the code does not show
(`GIVEN_UNKNOWN`), and for a lambda written at the call or bound to a
`val` (`lambda_givens`) each change its body makes (`GIVEN_CHANGE`, from
the Effect walk of the body), each function parameter of the function
around it that the body names, and `GIVEN_UNKNOWN` when it runs a
function value read out of storage. The bodies of the lambdas bound to a
`val` that it names are read with it (`given_scan_visit`). A call of one
of the lambda's own parameters is not counted: whoever runs the lambda
gave it.

**Who it is given to** (`HolderKind`), and what happens (`given_meets`):

- **a parameter of the function around the call** (`HOLDER_PARAM`): the
  function gets a clash that holds nothing, `Clash.given` ("gives this,
  as argument `given_at`, to what it was given for `params[runs - 1]`"),
  which `call_clashes` places at every call that names the function
  (`given_placed`). There the parameter is a function by name, and its
  clashes that wait for a function at that position are compared with
  what is given (`HOLDER_FN`): the Effects of a named function, the
  changes of a lambda, a clash of the caller when what is given is a
  parameter of the caller in turn. Exact: `go(plain)` and `go_nop(apply)`
  are accepted. When the caller gives a parameter of its own, the clash
  moves up one call; when it gives a function value read out of storage,
  the next case applies.
- **a function value read out of storage** (`HOLDER_UNKNOWN`: a field, a
  list element, a map value, a `var`, a global, the result of a call, a
  parameter of a lambda): the function behind it is taken to hold a view
  of every place a function reaches by itself. E0377 when what is given
  changes a global or a list behind a `shared` handle (an Effect of root
  `ROOT_GLOBAL` or `ROOT_SHARED` in either list of a named function, a
  change of a lambda), runs a function value of an origin the code does
  not show, or is one. A parameter is a clash again (`runs` is
  `RUNS_UNKNOWN`), placed at the callers.
- **the function behind the value is the one that gives**
  (`given_run_by_unknown`): `k.h(apply)` with `func go(r) { r(grow) }`
  behind `k.h`. A function that is given to a function value read out of
  storage is run with whatever that function likes for its parameters, so
  each of its clashes that waits for a function it is given meets a
  function nobody names: E0377 when it holds a view of a global while it
  runs one (`Clash.runs` with a hold that `unknown_reaches`), or hands a
  function on to one it is given (`Clash.given`: the function it hands on
  is compared as given to a function value read out of storage). Found
  by review of the first patch, which compared only what is given with
  the views the stored function may hold.
- **a method of the runtime, or a callee without a body, that is given a
  function which takes functions** (`HOLDER_STAGE`, `stage_gives`,
  `RUNS_STAGE` for a parameter): `hs.forEach(callgrow)` runs `callgrow`
  with the elements of a list of functions, and `gs.forEach(apply)` runs
  `apply` with a function nobody names. No call of a function value is
  written. Nothing holds a view there, so only the case above applies to
  what is given; a lambda answers for what it does with its parameters,
  which are function values of an origin the code does not show. When
  the method is given a view as well (the start value of `reduce`), a
  function that reads a view it is given after it ran a function it is
  given is E0377 too (`Given.beside_view`; `Clash.gives` carries it for a
  parameter).
- **a lambda as the function behind the value** needs no rule: a
  parameter of a lambda is a function value of an origin the code does
  not show, so a lambda that reads a view after it ran one, or hands it
  to a callee that does, is reported where it is written (#2376).

A named holder that hands what it is given on to a function value read
out of storage (`func x(f) { pick()(f) }`, reached as `go(x)`) is the
second case for what it was given; a change under one of its own
parameters is taken to lie where a function reaches by itself, since no
call names the argument.

**Through an interface.** `signature_clashes` keeps the `given` clashes
of the implementations with their parameters mapped to the signature's,
so `rs[i].each(apply)` is compared with every implementation of `each`.

**Four things the rule of #2376 did not reach, closed here because the
new clashes run into them:** a lambda as the only function argument of a
call was not asked for clashes at all (`call_may_clash`); a view and a
function that are both handed on to a function value (`func go(r, v, f) {
r(v, f) }`) made a clash that waits for `f`, and a lambda given for `f`
was not walked under the view when `go` does not call it itself
(`start_call`: `runs_holds` for a parameter that is only handed on,
`param_run_listed`); `gs.forEach(apply)` by name; and a method of the
runtime that runs functions out of its list. `gs.forEach(plain)` with
`func plain(g) { g() }` runs every function in `gs`, but the list of
`plain` says "runs its parameter", which is filled by the caller, and
here the caller is the runtime: the call was not one that runs a
function value of an origin the code does not show, though the function
around it was listed as one that does. `node_changes`
(`borrow_operands.c`) now emits `IRON_OPW_UNKNOWN` for a callee without
an Iron body that is given a function which takes functions and runs
one (`runs_a_parameter`), or a function value of such a type. So a view
of a global that is read after `gs.forEach(plain)` is E0377 as after
`gs[0]()`, in a function, in a lambda that is given to a function
value, and in a holder that puts what it is given in a list.

**Messages.** "cannot give `grow`, which adds to or removes from `xs`,
to a function value read out of storage: the function behind the value
may hold a view of `xs` while it runs it"; "cannot give `apply` here:
`go` gives it `grow`, which adds to or removes from `xs`, while `apply`
holds a view of it"; "cannot give `apply` to a function value read out of
storage: it holds a view of `xs` while it runs a function it is given,
and what the function behind the value gives it may be one that changes
`xs`"; for a method of the runtime, "to a method that runs it for the
elements of a list of functions".

**What it rejects that runs clean.** The stored half is a "may" rule:
`lab(xs[0])` with both read out of storage
(`tests/conventional/accept/generated/closures_func.iron`, listed in
`known.txt`), and a chain of handlers `middleware[i](note)` whose `note`
adds to a global (#2648, which has a narrower rule as an option). So is
a closure that changes a list behind a handle, given to a function value
read out of a global, when the caller gives two objects
(`compile_fail/borrow/view_may_hold_closure_given_to_stored_value.iron`;
the near misses of `stored` in the generated area `viewgiven` of #2698
are rejected for the same reason). The
ways out are an interface in place of the function value, whose
implementations are read, and the state given as an argument. In the
exact half, a holder whose own clash hands one of its parameters to
another is compared with a function value of an origin the code does not
show for that parameter (#2647).

**Not closed:** (a `shared` handle given beside the function, when the
view is of a list behind the handle, is closed by #2645, below.) The
by-name neighbours are #2565 and #2646. A view given to
`reduce` as its start value beside a function or a lambda that changes
the source by itself is #2651 (accepted by name on main; only the form
over a list of functions with a named function is closed here). The
initializer of a global and a lambda kept in a global `val` are not
walked by B3 at all (#2608). A `for` loop in place of the view is not
part of this rule: the holder's loop stops at the pin of the list.

**Tests.** `tests/compile_fail/borrow/view_read_by_function_value_given_a_function_*.iron`:
47 fixtures (the gap fixture of #2376 among them, as `_field`), each
E0377 in the three modes and a read of freed memory when built without
the rule (`borrow_view_read_memcheck.sh`).
`borrow_accept/view_given_near_misses.iron` is accepted in the three
modes and runs clean. The generated area `viewgivenfn`
(`prog_fuzz_borrow_viewgivenfn`, seeds 1 to 300) draws the shapes of
`viewread` with the view held by a function that runs a function it is
given, by ten routes to the holder (`param`, `chain`, `field`, `elem`,
`var`, `result`, `param_stored`, `giver_stored`, `stage`,
`stage_holder`) and four kinds of what is given (`named`, `lambda`,
`param`, `stored`).

### A handle given beside the function (#2645)

`k.h(b, func() { b.more() })` with `func holdh(b: shared Book, f) {
b.flush(f) }` behind `k.h`, and `flush` a method that holds a view of
`self.items` while it runs `f`. (A view is not taken through a handle,
E0370, so the view of what lies behind one is taken in a method of the
object.) The rule of #2570 compared what a function value is given with
the views of globals the function behind it holds or may hold. Here the
view is under a parameter of the holder, which a call that names no
function cannot place, and the change is under a local handle the lambda
captured, which is no Effect of the function around it. Accepted, with a
read of freed memory, for the function value a field, a list element, a
`var`, the result of a call and a parameter, for the handle a local, a
second name of one, a global, a parameter and one made by the function
that makes the call, and for a lambda written at the call, bound to a
`val`, or handed on as a function parameter.

**The clash carries the handle** (`Clash.beside`, `beside_named`,
`beside_name`). A call of a function value makes, beside the clash of
#2570 ("gives this, as argument `given_at`, to what it was given for
`params[runs - 1]`"), one more for each handle the call gives: the same
with `beside` the position of the handle (from 1) and `hold` the handle
as a place the callers can name (a parameter, the receiver, a global).
A handle that is a local of the function has no such place
(`beside_named` false, `beside_name` for a message): only a lambda of
that function changes behind it. The clash without a handle is made as
before and answers for what the function behind the value holds by
itself; the new one is read by `given_meets_beside` alone.

**What a lambda changes behind the handle** (`lambda_givens` with
`beside`, `ROOT_BESIDE`, `Given.local`). The Effect walk of the lambda's
body is run with the handle as one more root (`effect_root`,
`g_beside_place`): a change of a place under it is listed with the root
`ROOT_BESIDE` and the path from the handle on, whether the handle is a
parameter, a global or a local the lambda captured. A second name of the
handle (`val b2 = b`) has its root (`place_of`), and a callee that is
given the handle has its Effects brought through the argument
(`bring_effects`), so `func() { grow(b) }` and a bound lambda the lambda
calls are found. The root is not in force while the effects of another
function are computed (`compute_effects`), and is never an Effect of a
function. In a clash, a change of root `ROOT_BESIDE` is "behind the
handle this clash gives beside"; where the clash is placed it lands under
the argument (`behind_place`).

**Who it is given to** (`given_meets_beside`):

- **a parameter of the function around the call** (`HOLDER_PARAM`): the
  clash above (`given_beside_put`). Where a call names the function for
  that parameter (`given_placed`), each of its clashes that holds a view
  under its own parameter at the position of the handle, while it runs
  the function it is given at the position of what is given, is placed
  under the handle (`behind_place`) and compared with what is given as
  the rule of #2570 compares a view of a global (`given_meets_hold`): the
  changes of a lambda, the Effects of a function by name, a function
  value of an origin the code does not show; a parameter of the caller
  makes the ordinary clash "holds this view while it runs
  `params[runs - 1]`" of the caller, and so does a change of another root
  the callers of the caller may give the handle for (a global that is
  changed by name, with the handle a parameter there: `func w(x) {
  go(holdh, x, chg) }`, `w(gb)`). Exact: `go(plainh, b, func() {
  b.more() })`, a lambda that changes another object, and a holder that
  holds a view behind the other handle are accepted.
- **a function value read out of storage** (`HOLDER_UNKNOWN`): it is
  taken to hold a view of everything behind the handle. E0377 when a
  lambda given beside changes a place behind it (`Given.local`). A
  function by name and a function value read out of storage change what
  a function reaches by itself, which the clash without the handle
  answers. A parameter is a clash again (`RUNS_UNKNOWN`).
- **the function behind the value hands both on** (`giver_meets`, the
  first half): to a function value read out of storage, or to one it was
  given, which is not known where the clash is placed (the clash carries
  one handle and no other argument of the call, as #2647 says of the
  clash of #2570): compared as given to a function value read out of
  storage.
- **the function behind the value is the one that gives**
  (`giver_meets`, the second half): `func giver(b, h) { h(b, func() {
  b.more() }) }` behind `r` in `r(b, holdh)`, or behind `g` in
  `g(holdh)` with a giver that makes the handle itself or gives a
  global. What is given at the call is then the holder, and the giver's
  clash says what it is given and beside which handle: the handle the
  giver was given, a global, or a local of the giver, which is one place
  with nothing but itself. The clash of #2570 reads these too
  (`given_meets`), since the call that gives the holder may give no
  handle.
- **a holder, or a giver, that is given to a function value read out of
  storage** (`given_run_by_unknown`): the function behind the value may
  give `holdh` any handle and a function that changes behind it, and may
  give a giver the holder. E0377 for a function that holds a view under
  a parameter while it runs a function it is given, and for one that
  gives a handle beside something to a function value.
- **in a lambda that runs later** no caller is asked, as everywhere in
  the rule (`later_runs_given`): a function parameter that is given a
  handle there is taken as read out of storage, and a function parameter
  given beside the handle is a function value of an origin the code does
  not show (`func bind(h, f) { return func(x: shared Book) { h(x, f) }
  }`: the handle is a parameter of the lambda, which no caller of `bind`
  names). A holder named there with a hold no caller can name is
  compared as a call by name is (`given_meets_hold`, `clash_runs`).

**A function parameter that is handed on** (`start_call`,
`clash_waits_for`). The lambda a caller gives for a function parameter is
looked at where the parameter is handed to a call, and that was done only
when the operand list names the parameter as run (`param_run_listed`).
Two shapes were missed, with a handle and without one (so they are holes
of #2570 as well, closed here): a `val` copy of the parameter (`val f2 =
f`, then `go(holdh, b, f2)`), which the operand list does not name, and a
callee that gives the function a view (`func hgive(b, f) {
b.flush_give(f) }` behind `r` in `r(b, f)`, the lambda changing the list
and then reading the view it was given). The call is now followed as well
when the callee has a clash that waits for that parameter
(`clash_waits_for`), and the view parameters of the lambda are checked
there (`lambda_view_params`).

**A holder bound to a `val`** (`scan_visit`). `func w(x, f) { val h2 =
holdh; h2(x, f) }` handed no clash on to its callers, with a handle and
without one (`val a = apply; a(f)`): the scan that says which functions
can have a clash at all read the callee of a call from the summaries
alone, and a call through a `val` that is bound to a function has none
there. It reads the bound function now (`target_of`), as the walk does.

**A holder that gives its view to a lambda** (`lambda_view_is`,
`Given.node`). `gov(show, b, func(v) { ... })` with `show` giving the
lambda a view of `b.items`: the changes of the lambda were compared with
the view as if it were held for the whole body, which rejected a lambda
that changes the list after its last read of the view or does not read
it, and a function parameter the lambda runs before it reads the view
(`func z(x, g) { gov(show, x, func(v) { g(); v[0] }) }`) was made a clash
"gives the view to `g`", which no caller could place: accepted. The view
parameter of a lambda written in the function walked is now that view for
the second walk (as `lambda_view_params` does for a call that names the
holder), which compares what the body does while the view is read, and
makes the clash "holds this view while it runs `g`" of the function.

**Through an interface.** `signature_clashes` maps the handle of a clash
(`hold` when `beside_named`) to the parameter of the signature as it
maps a hold.

**Messages.** "cannot give this closure, which adds to or removes from
`b.items`, to a function value read out of storage that is given `b` as
well: the function behind the value may hold a view of `b.items` while it
runs it"; "cannot give `holdh` here: `go` gives it this closure, which
adds to or removes from `b.items`, while `holdh` holds a view of it";
"cannot give `holdh` to a function value read out of storage: it holds a
view of `b.items` while it runs a function it is given, and what the
function behind the value gives it may be one that changes `b.items`".

**What it rejects that runs clean.** The stored half is a "may" rule, as
that of #2570: a holder that reads its view before it runs the function,
or holds none, is rejected with a lambda that changes behind the handle
(`ok` in name only: `k.h(b, func() { b.more() })` with `plainh` behind
`k.h`); a function that holds a view behind a handle parameter while it
runs a function parameter is not given to a function value read out of
storage at all; a lambda that runs later and hands its handle parameter
and a function parameter of the function around it to a function is
rejected whatever its callers give. The way out is the call by name, or
an interface in place of the function value. A lambda that changes
another object, only reads, or changes a number behind the handle is
accepted by both halves.

The parameter half has the over-rejection of #2647, for the same reason
(the clash carries one handle and one given argument, not the other
arguments of the call): a function parameter that is given a giver and a
holder, or a giver and a harmless function, by the function it names
(`ggf(giverf)` with `g(holdh, rd)` inside `ggf`) is rejected where the
call by name is accepted. Three reduced programs are on #2647. The
plainest member: two levels of function parameters, `go2(go, holdh, b,
nop)` with `q(r, b, f)` inside `go2`, are rejected whatever is given,
since `holdh` is then taken as given to a function value read out of
storage. And a function that is given the holder and writes the closure
for it (`func giver(x, h) { h(x, func(v) { v[0]; x.more() }) }`,
`giver(b, show)`) is rejected although the closure reads the view first:
the clash of `giver` lists the changes of the closure without the reads
of its view parameter (#2672).

**Not closed**, each accepted by name on main as well, with a read of
freed memory (#2665): the handle the function value is given is the
result of a call (`same(b)`), a `var` that was assigned the handle, a
name bound by destructuring a tuple: `place_of` gives each a root of its
own, so the change under `b` is not under it. (A parameter of a lambda
that is called by name stands for the place of its argument since
#2677.) A handle read out of a field or an element,
and a function given beside that takes the handle as its own parameter
(a bound lambda among it), are #2646.

Not a function given beside a handle: a function value that is given
handles only, whose function holds a view behind one while it changes
another (`ap(w2, b)` with `q(x, x)` inside `ap`, `ap(w, gb)` with `w`
changing the global by name) is closed for a function parameter by #2666,
below. The same through a function value read out of storage (`ws[0](b,
b)`) is closed by not keeping such a function (#2666, below). A lambda that runs later, captures a handle parameter and names a
holder and a function that changes a global (`func mk(x) { return func()
{ holdh(x, chg) } }`, `mk(gb)()`) is accepted by name as well (#2667).

**Tests.** `tests/compile_fail/borrow/view_read_by_function_value_given_a_handle_*.iron`:
39 fixtures (the gap fixture of #2570 among them, as `_field`), and four
`view_read_by_function_value_given_a_function_*` for the shapes without
a handle (`parameter_bound_to_val`, `view_given_parameter`,
`holder_bound_to_val`, `lambda_given_view_runs_parameter`), each E0377
in the three modes and a read of freed memory when built without the
rule (`borrow_view_read_memcheck.sh`); the compiler before this change
accepts all 43. `borrow_accept/view_beside_near_misses.iron` is
accepted in the three modes and runs clean. The generated area
`viewbeside` (`prog_fuzz_borrow_viewbeside`, seeds 1 to 300) draws what
the view is of (a list, the bytes of a String, a list in an object in a
field), sixteen routes to the holder (`param`, `chain`, `field`, `elem`,
`var`, `result`, `param_stored`, `giver`, `giver_stored`,
`holder_stored`, `giver_only`, `later`, `through`, and on a copy of the
stream `val`, `giveview`, `giveview_param`), the handle (a local, a
second name, a global, a parameter, one made by the function that makes
the call), what is given (a lambda, one bound to a `val`, a lambda that
gives the handle to a function, a function by name, a function
parameter) and six near misses. Of the 300 programs, 154 read freed
memory: the compiler before this change accepts 141 of them and rejects
13, and this one rejects all of them; 28 are near misses that the "may"
half rejects (22 of them newly), and 118 are accepted and run clean.

### A function parameter that is called with places (#2666)

`ap(w2, b)` with `func ap(q, x) { q(x, x) }` and `func w2(x: shared Book,
y: shared Book) { x.both(y) }`, where `both` holds a view of `self.items`
while it adds to the list of the other. `w2` has an ordinary clash
(#1765: "holds a view under parameter 1 while it changes what is under
parameter 2"), which a call that names `w2` places on its arguments:
`w2(b, b)` is E0377. The call `q(x, x)` names no function, so nothing
was placed, and the rules of #2570 and #2645 follow a *function* that is
given to the value, not the handles. Accepted, with a read of freed
memory, for one handle given twice, a handle and a global the function
changes by name (`func w(x) { holdh(x, chg) }`, `ap1(w, gb)`), a view
and a handle (`r(v, q)` with `func rdq(v, q) { q.more(); v[0] }`), the
handle a local of the function that makes the call, a global, a second
name; the parameter handed on, bound to a `val`, called in a lambda; the
function named further down or the handles given further up.

**The record** (`Clash.calls`, `CallRec`, `value_call_record`). A call of
a function the function was given (`fn_param_index`: the parameter, or a
`val` bound to it) makes a clash of the function that holds nothing:
"calls what it was given for `params[runs - 1]` with these arguments".
Each argument (`CallArg`, from `av_of_arg`) is

- a place its callers can name (`named`, `at`: a parameter, the receiver
  or a global, and a path), or a place of the function's own (`own`: a
  local, rooted at its symbol, which is one place with nothing but
  itself; two arguments with one symbol are one place);
- for a view, the same with what it is a view of (`view`, `view_of`,
  `owns`, `elem`, as `view_source_hold` says it);
- a function by name (`CARG_FN`) or a function parameter of the function
  (`CARG_PARAM`);
- nothing (`CARG_NONE`): a lambda, a function value read out of storage,
  an expression that is no place.

A record is made for every call of a function parameter, also one with
no place among its arguments (`r(q)`, `q()`): the function given may be
one that hands a local on or changes a global through a function it
gives (third probing round: `func top(r, q) { r(q) }`, `top(z, grow)`).
The records are kept for the program and shared (`call_rec_of`), so two clashes with the same
arguments compare equal by address; `clashes_hash` hashes what a record
says, not where it is. The scan that says which functions can have a
clash (`scan_visit`) counts such a call.

**Placing it** (`calls_placed`, `call_record_meets`, `value_fn_placed`).
Where a call names the function that has the record, its arguments are
read as they are for a clash (`av_of_call`), and the arguments of the
record are placed through them (`av_through`, which is `effect_place` for
arguments that are no nodes: `av_effect_place`). What the call gives for
the parameter decides:

- **a function by name**: its clashes are placed on the arguments of the
  record as `call_clashes` places those of a callee. A clash that holds
  one place and changes another: one root is E0377, two roots that the
  callers of the function walked name are a clash of that function
  (`clash_add`). A clash that reads a view after it ran a function value
  read out of storage (`RUNS_UNKNOWN`): `unknown_held` with the view on
  the argument. A record of that function in turn (it hands the places on
  to a function it was given): placed again, up to `VALUE_DEPTH_MAX`
  functions deep. A clash that reads a view after it ran a function it
  was given (`Clash.runs`) is placed too, see "The function that holds
  the view is given as a value". A clash that gives something to a
  function it is given (`Clash.given`, `Clash.gives`) is left to #2570
  and #2645;
- **a function parameter of the function walked**: a record of that
  function, with the arguments as it names them (`call_record_put`), so
  `func mid(q, x) { ap(q, x) }` says what `ap` says;
- **anything else** (a lambda, a function value read out of storage):
  nothing. See "Not closed".

Exact: the verdict is that of the call by name with the same arguments.

**A view argument with no one name** (the second walk). `var v =
self.other.view(); if k > 0 { v = self.items.view() }; q(v, o)`: the
first walk has no place for `v`. The second walk, which has the views an
argument may be (`views_given_for`), makes one record for each
(`value_call_record`), and places a record of a callee once for each
view such an argument of the call may be (`calls_placed`). Found by the
first probing round.

**A view the function holds while it calls its parameter**
(`Clash.run_with`, `run_with_changes`). `func hc(q, o) { val v =
self.items.view(); q(o); v[0] }` with `func grow(o: shared Book) {
o.more() }`, `b.hc(grow, b)`: here the function behind the parameter has
no clash at all, only a change under its own parameter, and the clash is
that of `hc` ("reads this view after it ran what it was given for `q`",
`Clash.runs`, #2376). That clash was compared with the globals the
function named by the caller changes (`function_changes_held`), and a
change under a parameter of that function had nowhere to land. The clash
now carries the arguments of the call that runs the parameter (the same
record), and where a call names the function, each Effect of that
function that is rooted at one of its parameters is placed on them and
compared with the view: one root is E0377, two roots the callers name are
a clash of the function walked. When the caller gives a function
parameter of its own, the clash it gets keeps the record, placed through
the call (`call_rec_through`). Found by the first probing round.

**The function that holds the view is given as a value**
(`value_runs_placed`, `run_changes`). `func z1(q, x) { x.hc(q, x) }`,
`func top(r, q, x) { r(q, x) }`, `top(z1, grow, b)`: the clash of `z1`
that waits for `q` (with its record) was passed over when `z1` was
reached through a record instead of a call by name. It is placed on the
arguments of the record now: the hold through them (`av_clash_hold`), and
what they give for the parameter it waits for decides as at a call by
name. A function by name: what it changes under its parameters lands on
the arguments of `run_with` (`run_changes`, which is `run_with_changes`
for arguments that are no nodes; the globals it changes are asked with
`function_changes_held`). A function parameter of the function walked:
the clash is that function's (`runs_clash_put`). Found by the second
probing round.

**A view of a place of the function's own** (`Clash.held`,
`runs_clash_put`). `func z(q) { val n = shared Book(); n.hc(q, n) }`,
`z(grow)`: the clash of `hc` lands on `n.items`, which the callers of `z`
cannot name, so `z` had no clash to hand up, and `z(grow)` was accepted.
The view matters to a caller only when the function is run with that
same place, so `z` gets a record with one more part: "reads a view of
this place of its own (`held`, a record of one argument) after it called
what it was given for `q` with these arguments (`calls`)". It is made
only when an argument of the record has the root of the view. Where a
call names the function, `run_changes` compares what the function
changes under those arguments with the view; where it gives a function
parameter of its own, the record goes up as it is. The same record is
made for a view the function takes itself and reads after `q(n)`
(`view_hold_may_change` says such a call may change the view, so the
second walk holds it there). Found by the second probing round.

**A change through a function that is given by name** (`Clash.changed`,
`value_change_met`, `gives_by_value`). `func gi(o) { ap1(grow, o) }`
changes `o.items`, and what a function changes (`effects_of`) does not
say so: only the record of `ap1` knows what `ap1` calls its parameter
with, and records are clashes, which are computed after the effects. So
the change is kept with the clashes: where a record meets a function by
name, each Effect of that function (and each such change of that
function in turn) is placed on the arguments of the record, and

- the first walk makes it a change of the function walked for its
  callers (`Clash.changed`: nothing held, `change` as an Effect), when
  they can name the place;
- the second walk compares it with the views that are held at the call
  (`Structural.call_own`, the views the flow says are read after it, and
  the views held around a lambda), and makes a clash for a view under
  another root (`note_clashes`). Views alone: a list that changes under a
  loop or under a pointer to an element stops the program at its pin.

A callee that has such a change is treated at a call by name as if the
change were one of its effects (`call_clashes`, and `view_hold_may_change`
for the flow), and a function that is run while a holder reads a view
afterwards is asked for these changes beside its effects, and for what a
function changes that it calls because it was given it (`run_changes`:
`hq(ap1, grow, b)`). A view held across `ap1(q, o)` with `q` a parameter
of the function makes its clash that waits for `q` carry the arguments
(`call_record_meets`).

Only a function that gives a function to a call, by itself or through
what it calls, can have such a change (`gives_by_value`, one scan of the
body per function, kept for the program): no other callee is asked for
its clashes on this account, and the scan that orders the functions
(`scan_visit`) follows a call of such a callee even when no argument
carries a place (the change may be of a global). In `call_clashes` the
clashes the callee holds itself are placed before the records and these
changes, so a report that an older rule made is still the one that is
made. Found by the second probing round.

**A handle with no name** (`temp_place`, `Av.temp`). `zp(grow, shared
Book())` with `func zp(q, n) { n.hc(q, n) }`, and the same with the
result of a call (`zp(grow, mk())`): the argument is no place, so the
record of `zp` had nothing to land on. An argument that is a handle and a
call, a construction or `shared T(...)` is a place of its own for the
length of the call: a symbol made for the node (`g_temp_symbols`, named
"the object given" in a message), which no other expression can name, so
the only clash it can take part in is with itself, through one parameter
that the callee uses twice. A record that carries it up as an argument of
a function parameter keeps it as a place of the function's own. Found by
the fourth probing round.

**A closure under a view of the callee** (`lambda_value_changes`,
`Structural.change_sink`). `gs.h0(func() { ap1(grow, gs) })`, where `h0`
holds a view of `self.items` while it runs what it is given: the rule of
#2570 lists what the body of the closure changes (`lambda_givens`), and a
change through a function given by name was not among its effects. The
body is walked once more for calls whose callee has such a change or a
record (`value_scan_visit`), with the changes collected instead of
compared (`change_sink`), and each is listed as a change of the closure.
The same facts are read where the older rule asks what a function that is
given changes of a global (`function_changes_held`, `given_meets_hold`
and the loop for a holder that is not known: `changed_effects_of`), so
`gs.h0(gi0)` with `func gi0() { ap1(grow, gs) }` is reported by it. As
for a plain change, that rule counts a function that is given as run: a
holder that gives `gi0` to a function that ignores it is rejected, as it
is for `func ggs0() { gs.more() }` before this change. Found by the
fourth probing round. The walk follows a closure bound to a `val` that
the body calls or gives (`val inner = func() { ap1(grow, gs) }`, `t1(hg,
func() { inner() })`: `value_scan_bound`, fifth round), as the walk for
its plain changes does.

**Through an interface.** `signature_clashes` maps the parameters a
record names (the roots of its places and its function parameters) to
those of the signature, as it maps a hold.

**Messages.** "cannot give `w2` here: `ap` calls it so that it adds to
or removes from `b.items` while a view of it that it holds is in use",
with the view in the function and the line of the change; when the
function is named further down, "cannot call `ap_fn` here: through it
`ap` calls `w2` so that it ..."; for the view held by the caller of the
parameter, "cannot give `grow` here: `Book.hc` calls it so that it adds
to or removes from `b.items` while `Book.hc` holds a view of it". Four
older fixtures whose function is given to a function that calls its
parameter (`view_read_by_function_given`, `_given_to_init`,
`view_read_by_handed_function`, `view_read_by_handed_parameter`) are
reported through the record of that call now, still E0377, with the
wording above. One
fixture of #2344, where a value that holds a builder is given beside the
function to a function that calls its parameter
(`view_read_by_builder_function_given`), is reported by this rule before
the operand rule now, and says "cannot give `show` here: `apply` calls it
so that it changes `rows[..].sb` while a view of it that it holds is in
use" where it said "`rows[..]` is lent to this call".

**What it rejects that runs clean.** Nothing that the call by name
accepts: all near misses of the fixtures and of the generated area are
accepted. As for a call by name, a "may" stays a "may": a parameter that
is called under a condition counts as called. A handle with no name is a
place now, so what an older rule says of a named handle it says of this
one too: `mk().hc(c1, t)` with `func c1(o) { t1(ap0, hello) }` (a
function that changes nothing and gives a function to one that hands it
on) is rejected as `s.hc(c1, t)` is before this change ("it runs a
function value, which may change ..."), and was accepted when the
receiver had no place (fifth round, 37 programs of one shape).

**On top of the handle with no name (#2646, #2669).** Main gained
`Place.behind` ("some object of this type, behind a handle with no name")
while this change was open, and a record follows it:

- An argument of a record whose handle has no name where the record is
  placed (a field of an object, the result of a call, an element: `far`,
  or no place at all with a handle type) lands on the behind place of its
  type when a *view* is placed (`av_effect_place(for_view)`), and
  `run_changes` and `value_fn_placed` compare with `one_root`, so
  `apply2(two, x, l.b)` and a holder given alone meet a change behind any
  handle to that type. A `shared T()` written as an argument is a fresh
  object (`temp_place` carries the type, `handle_known` says
  `HANDLE_FRESH`): nothing else names it.
- A binding that a record brings from another function is not a private
  local of this one (`binding_escapes` answers true for a symbol the
  function never names).
- **The parameter route is exact** (the decision on #2666). The rule of
  #2646 takes what a function changes behind a handle parameter to be
  some object of the type when the function is given as a value
  (`function_changes_held`). Where a record says which arguments the
  function is called with and `av_effect_place` places the change on
  them, `run_changes` compared exactly that place with the view, and the
  "may" answer is not asked for that change (`with`, `with_count`): `b.held(grow,
  c)` with another object is accepted, `b.held(grow, b)` is E0377. A
  change the record does not place (a handle with no name, a global the
  function names) is still asked.
- A method of the runtime that runs what it is given over a list
  (`forEach`, `map`, `filter`, `reduce`: a method with an empty body on
  an array receiver) keeps it as far as the kept rule goes
  (`given_not_kept`).

Rejected and clean with these (the compiler before this change accepts
the three calls, and they run clean under valgrind): a function with a
clash between its handle parameters that a function returns and the
caller runs at once with two objects (`ap_ret(w2, b, c)`: it is kept,
the decision on #2666), the function that calls its parameter given to a
function parameter beside two objects (`ap_fn(ap_two, b, c)`: the same),
and a list of handles given beside it (`lp(w2, [b], c)`: the element has
no name, so it is some object of the type). In the generated area, the
near misses with two objects where the function is given by a function
(`fn_on`) or the holder is reached through another function with a
handle that is not a local are rejected the same way (`g.stale_only`);
the rule of #2646 rejects those on main already.

**A function value read out of storage** (`ws[0](b, b)`, `k.h(b, b)`,
a `var`, a global, the result of a call): what is behind it is not known
at the call, so nothing can be placed there. The decision on #2666
(option A) is that a function with such a clash is not kept
(`kept_functions`): a function whose clash a call places on its
arguments with a `shared` handle parameter among them (what it changes is
behind a handle parameter, or it holds a view behind one while it changes
a global or another handle parameter) may be called by its name, through
a local `val` bound to it, and given to a parameter of a function with a
body whose summary says the parameter is not kept (stored, returned,
flowing into another parameter) and that only calls it, hands it on to a
function that does not keep it either, or binds it to a local `val` used
the same way (`param_plainly_used`). A function that puts what it is
given in a local `var`, a list, a tuple, an object, a map or through a
generic function and calls it from there keeps it for the length of the
call: that call names no parameter and has no record
(`..._kept_in_callee_*`, six fixtures). Anywhere else, the name is E0377:
"cannot use `w2` as a value that is kept: it holds a list or a view
behind one of its parameters while it changes what is behind a `shared`
handle it is given, or behind a global, and where a function value read
out of storage is called nothing says whether the two are one object".
That covers a list or a map literal, a field (an `init` that stores it
keeps it), an assignment, a `var`, a `return`, a function value or a
method of the runtime it is given to (`gbs.forEach(holdg)`), a parameter
that is kept, and a global whose initializer names it (reported where the
global is read: B3 does not walk the initializer of a global). The rule
is a "may" rule of the kind #2570 and #2645 use: a program that keeps
such a function and only ever calls it with two objects is rejected; the
way out is the call by name or a function parameter. In the repository
it rejects nothing besides its fixtures.

**Not closed.**

- *The function behind the parameter is a lambda* (`ap(func(x, y) {
  x.both(y) }, b)`, and by name `val l = func(x, y) { ... }; l(b, b)`):
  a lambda has no clashes between its own parameters (#2677).
- *A `for` loop that is running while the parameter is called* (`for s
  in self.items { q(o) }`): no clash waits for a function there, since
  the pin of the list stops the run (#2688).
- *A function that holds a view behind its handle while it runs the
  function it is given* (`func hcy(x, q) { x.hc(q, x) }`) has no clash
  between its handle parameters, so it may be kept, and `[hcy][0](b,
  grow)` is accepted (#2910; main accepts it too).
- A record more than `VALUE_DEPTH_MAX` (8) functions deep is not
  followed. A program needs that many functions that each give a
  function to a function parameter of the next.
- The origins of a handle that a call by name does not follow either
  (#2665, #2646) are not followed in a record.

**Tests.** `tests/compile_fail/borrow/view_read_by_function_value_given_places_*.iron`:
55 fixtures, each E0377 in the three modes and a read of freed memory
when built without the rule (`borrow_view_read_memcheck.sh`); the
compiler before this change accepts all 55. Sixteen more,
`..._given_places_kept_*`, keep such a function (a list, a field through
`init`, a `var`, a global, a returned function, one given to a lambda
that calls it, one given to a function value, one a callee keeps, a
handle and a global, `forEach`); `borrow_accept/view_places_kept_near_misses.iron`
calls and gives it where its arguments are known and keeps functions
without such a clash.
`structural_two_names_by_function_value_given_places.iron` is the same
with a `for` loop in the function that is given (it stops at run time).
`borrow_accept/view_places_near_misses.iron` is accepted in the three
modes and runs clean. The generated area `viewplaces`
(`prog_fuzz_borrow_viewplaces`, seeds 1 to 300) draws what the view is
of, five kinds of function (two handles, a holder with a lambda inside, a
handle and a global, a view and a handle with the view a `val` or a
`var`, the view held by the caller of the parameter), nine routes and
four near misses; for the view held by the caller, ten more ways the
method and the function meet (a local handed on, the holder given as a
value, the view held across a call given the parameter or the function,
the function making its change through one it gives, the method running
a function that calls what it is given, the function that hands a local
on given as a value, a change of a global two functions down, a handle
made where it is given, a closure that changes the global through a
function it gives).

### A lambda that is run with places (#2677)

A clash (#1765) is a fact of a function declaration: its roots are the
receiver, the parameters that are a handle, a view or a `var`, and
globals, and a call places it on its arguments. A lambda has no such
fact. In the body of `val l = func(x: shared Book, y: shared Book) {
x.both(y) }` the two places are rooted at two parameters of the lambda,
which no caller of the function around it names, so the clash of `both`
was dropped there (`place_effect` fails), and where the lambda ran with
arguments nothing put them in the place of its parameters: `l(b, b)`,
`ap2(l, b)` with `func ap2(q, x) { q(x, x) }` and the same with the
lambda written at the call were accepted and read freed memory, while
`w2(b, b)` with a function of that body is E0377. A handle the lambda
captured beside one parameter (`func(x) { x.both(b) }`, `l(b)`) was the
same miss, and so was the change itself: what a bound lambda changed
behind its parameter was no Effect of the function that called it with
its own parameter (`func t(q) { val g = func(x) { x.more() }; g(q) }`),
and nothing held under a loop or a view of the caller (the bound lambda
of #2646; `for_val_lambda_changes_parameter`, which stopped at the pin).

A lambda has no callers but the calls of the function it is written in,
so no summary is made for it: its body is read again where it runs with
arguments that are places, with each parameter standing for the place of
its argument (`g_subst`, read by `place_of` and `view_source_hold`), and
the rule compares what it compares anywhere. A report is the one the
body would get with the arguments written out, at the statement of the
body, with a note that says where the lambda runs and what stands for
what (a `related` step of the path, which `emit` in `borrow.c` prints as
the note of a B3 diagnostic). When the two places are parameters of the
function around the lambda, the reading leaves a clash of that function,
and its callers are asked as for any other.

**Which parameters** (`subst_push`): those that are a root of a function
with a name (`effect_root_named`): a handle, a `var`, a value that holds
a builder, and a view, whose place is what the argument is a view of
(`view_holds_of` gives the flow that view for the parameter while the
reading lasts, and nothing where the body is read without arguments).
The argument must be a place
the function names (`av_of_arg`): a handle read out of a field or an
element (`far`), the result of a call and a `var` that was assigned are
not followed, for a lambda as for a function (#2646, #2665).

A parameter that is a function stands for what it was given (`Subst.fn`,
read by `function_value`, `bound_lambda` and `target_of`): a function
with a name, a lambda of the function walked, or a function parameter of
the function around the lambda. So a lambda that is itself the holder
(`val h = func(q, x) { q(x, x) }` with `h(w2, b)`, or `h` given a
lambda) is read as the function of that body would be summarized. A
call of such a parameter runs what the function it stands for runs, so
it is no call of a function value of unknown origin (`runs_unknown`)
when that function and the functions it is given are known; the same
for a call of a function by name that is given such a parameter
(`func(w, k, r) { rdf(w, k, r) }`).

A lambda is entered again while it is read when the lambda it is given
calls it (`h(func(x, y) { h(w2, x, y) }, b, b)`): a lambda cannot name
itself and a name is in scope after its `val`, so such readings end
(`bound_enter_at`). A parameter of the inner reading
whose argument is no place hides the entry of the outer one
(`Subst.none`).

**Where it runs with places:**

- a call by the name of its `val` (`start_call`, `run_bound` with the
  arguments; the Effect walk in `effect_visit` does the same, so the
  function around it changes what the lambda changes behind its
  argument);
- a call of a function that calls what it is given with places it says
  (`Clash.calls`, #2666): the lambda is an argument `CARG_LAMBDA`, which
  `call_record_meets` follows through the functions that hand it on, as
  it follows a function by name, and the arguments of the last record
  are what the lambda is run with (`PendingRun`). Its body is read once
  for each record, under the holds the call gives the lambda
  (`run_pending`), the lambda written at the call as well as one bound to
  a `val`. A lambda never enters a record: no other function reads its
  body.

Both walks make these readings; none is made while another function is
read (`compute_effects`, `compute_clashes` put the table aside). A
reading is made once for each state it is made in (`bound_enter`): the
walk, the entries of the table the reading can depend on
(`subst_seen_by`: those of the lambda's own parameters, of the lambdas
it is written in, whose parameters its body can name, and of the
lambdas a function parameter among those stands for, and so on, the
latest entry of each parameter; not those of a lambda written
elsewhere, nor where an argument is written, or a lambda that calls
another twice, and that one a third twice, would be read once for every
path),
whether the statement is after a change that is waited for (`later`,
`asked_later`), and the holds. A lambda that a record reaches is read
only when something stands for one of its parameters: a lambda without
parameters that is given to a function is read where it is written, as
before.

**A closure made in a reading.** A lambda written inside a lambda can
name the parameters of the one around it, and it is a value: it can be
called after the lambda around it was entered again with other
arguments (`again(m, k, p)`, where `again` enters the maker of `m` with
the two handles in the other order and that entry calls the `m` it was
given). Such a closure is read with the parameters around it as they
stood where it was given or bound, not as the latest entry has them:
the argument record keeps the height of the table (`Av.env`,
`PendingRun.env`, `Subst.env`), and a reading of the lambda first puts
back the entries of the lambdas it is written in as they were below
that height (`subst_restore`), or hides them when there were none.
`closure_of_an_earlier_entry` is the wrong program of this shape, and
its mirror, which calls the closure with the other handle, is a near
miss.

**Read where it is written.** The walk also reads every lambda where it
is written, for what its body does whatever it is run with; there its
parameters stand for nothing, also when that reading is inside a reading
of the same lambda with arguments (the lambda around it was entered
again): `walk_visit` hides them for the body and `walk_leave` puts the
table back. Without it `val s = func(g, z) { g(z) }` written in a lambda
that is entered again by the lambda it is given was read with the `g` of
the first entry, which is that lambda, without end (the budget report
for four lambdas).

**A parameter that stands for the function's own.** When the lambda is
given a function parameter of the function around it (`o(v, q, f)` in a
method `give(q, f)`), the call `r(k)` in the reading is the call `f(q)`
of that function: it is recorded for the callers as that call is
(`fn_param_index`), and it is no call of a value of unknown origin.

**A function with a name called in a reading.** `func(w, k, r, s) {
rd2(w, k, r, s) }` with `r` standing for a function: whether the call
runs a function value nothing shows is asked of the list of `rd2`
(`named_runs_unknown`), which says which of its parameters it runs
(`IRON_OPW_UNKNOWN` with the index): one that is given a function with
a name, a lambda or a function parameter of the function walked runs
what is known, and a parameter it never runs may be given anything
(`o(v, q, show, made())`). A run without an index (the callee calls its
parameter through a second name, through a lambda of its own or through
two other functions) cannot be told from a value read out of storage and
is rejected (#2704, correct programs that are rejected).

**The budget.** A lambda written at a call is read where it is written
and once more with what it is run with, and so is every lambda inside
each of those readings: lambdas written one inside the other, each given
the handles of the one around it, double the readings at every level.
Past 2000 readings in one function (`READINGS_MAX`; no program of the
repository needs more than 60), or 64 readings inside one another, the
checker stops and the function is not accepted: E0377 "cannot check this
call: the lambdas of this function run each other in more ways than the
checker follows" (`lambda_readings_past_the_budget.iron`, sixteen levels;
ten are enough). A reading that is not made could be the one that is
wrong, so the limit rejects and does not skip.

**The flow.** The view flow runs the body of a bound lambda at the call
of its name, and now also at a call of a second name (`val r = l`,
`known_lambda` in `view_check.c`): without it a view parameter of a
lambda called by such a name was read after nothing.
The second walk holds a view only at the events the flow
says may change it (`view_hold_may_change`), and the flow runs before
any lambda is read with its arguments. An event whose change has another
root than the view is kept when one of the two roots is such a parameter
of a lambda (`lambda_root`): the reading with the arguments says whether
the two are one place.

**Where the runs are seen, and where not** (the decision on #2677). The
rule of #2646 holds a parameter of a lambda that is a `shared` handle as a
handle of unknown origin, which may be the object of every handle of its
type (`one_object`). That rule now applies only where a run of the lambda
is not read. A lambda whose every run is read with its places
(`lambda_param_seen`) keeps its parameters as the parameters of a
function with a name are kept (`handle_now` says `HANDLE_PARAM`): where
the lambda is written they stand for nothing, and each reading with
arguments compares the places it is given. Such a lambda is written where
it is called, or is given or bound to a local `val` and used only where
it is called by that name with places for its handle arguments, given to
a parameter of a function with a body whose summary does not keep it
(`given_not_kept`: not stored, returned or passed into another
parameter; that function's records say what it calls it with), or bound
to another local `val`. Any other use (a field, an element, a `var`, a
global, a `return`, a function value or a method of the runtime it is
given to, a parameter that keeps it, a handle argument that is no place)
keeps the "may" rule for every parameter of that lambda: `again(m, k, p)`,
which gives the closure `m` to a function parameter, is rejected in the
function that wrote it (`view_read_by_given_closure_earlier_entry`). So
`l(a, b)` with two objects and `with_a(b)` with a captured handle and
another object are accepted, and `l(b, b)` is E0377 at the statement of
the body. A lambda or a function that is given to such a lambda is seen
as well when the body of that lambda only calls the parameter, directly
and not inside a lambda of its own (`given_to_calling_lambda`: `h(func(x,
y) { h(w2, y, x) }, a, b)` with `val h = func(q, x, y) { q(x, y) }`), and
the kept rule of #2666 lets a function with a clash between its handle
parameters be given there.

A handle argument that is no place with a name (read out of a field or an
element, the result of a call) stands for nothing: a call by name with
such an argument is no seen use (`handle_args_placed`), and in the
reading of a lambda that a function calls with such an argument the
parameter is a handle of unknown origin (`subst_push` enters it as
`none`; `l(b, d.s)`, `each2(l, [b, b])`).

What a seen lambda changes behind its parameter is no Effect where the
lambda is written (`effect_root_named`): the readings with places say it
all. One exception: in the list of what the function changes *for its
callers* (`g_listing_effects`), a seen lambda that is given to a function
keeps the change behind some handle of its type (`ROOT_BEHIND`,
`lambda_param_given`). The reading with the places that function calls
it with compares the views held in this function and leaves nothing in
that list, so without it `func w(o) { ap1(func(k) { k.more() }, o) }`
changed nothing as far as `b.hc(w, b)` could tell; it now changes behind
some handle, as `ap1(grow, o)` does. A lambda that is only called by the
name of its `val` is read by the effect walk with its places and is
exact there.

Rejected and clean for this (two programs that were near misses of the
first version of this change, where every parameter of a lambda stood
for its place): a closure over a handle that a second closure calls after
the maker was entered again with the handles in the other order, and a
closure over a handle parameter given to a lambda that enters its maker
again; each entry runs its closure with its other object, and the
closures are given to function parameters of lambdas, so the "may" rule
answers.

**Not followed.** A lambda that is stored and called from storage (a
field, an element, a `var`, a global, the result of a call) runs with
arguments no reading sees: the stored route of #2666. Its parameters may
be any handle of their type (above). The same route the
other way round: a lambda that calls its function parameter with one
object twice, given a function value out of storage (`h(mk(), b, b)`),
is the call `r(b, b)` of that value. Nothing follows that call, and the
function behind the value is rejected where it is kept
(`view_read_by_function_value_given_places_kept_lambda_holder`, the
stored route of #2666). What a function or
a lambda that is given to a function changes behind the handle that
function calls it with is no Effect of the function that gives it
(`named_function_effects`: "its parameters are the callee's to fill"),
for a function with a name as for a lambda (`func t(q) { ap1(grow, q) }`
under a view of `q`'s list: the second item of #2646). A view argument
is held for the whole body of the lambda: a lambda that reads the view
it is given and then changes behind a handle it is given, or never
reads the view, is rejected when both are one object, though the
function with a name of the same body is accepted (#2691, a correct
program that is rejected). A lambda that runs its own function parameter
under a view, or gives it to a method that does, is rejected where it is
written, whatever it is given (#2567).

**Tests.** `tests/compile_fail/borrow/view_read_by_lambda_given_places_*.iron`:
61 fixtures, each E0377 and nothing else in the three modes and a read of
freed memory when built without the rule (`borrow_view_read_memcheck.sh`);
the compiler before this change accepts 55 (`effect_holder` is also what
#2666 reports, and five guard the seen uses: the rule of #2646 rejects
them on main). They cover the lambda called by name, given,
handed on, nested, with a capture, a global, a view parameter, the lambda
that is the holder (`holder_*`, entered again in `holder_entered_again*`),
the lambda called inside a lambda that is read (`inner_called*`,
`three_deep`, `inner_calls_outer`), a view beside a function parameter
(`view_and_function_parameter`, `view_and_function_handed_on`), a view
lambda called by a second name (`view_parameter_second_name`,
`view_holder_second_name`), a closure called by a later entry of its
maker (`closure_of_an_earlier_entry`,
`closure_given_while_maker_entered_again`), the function parameter of the
function around the lambda (`function_parameter_of_the_function`) and
the change as an Effect of the function around the lambda (`effect_*`).
`borrow_accept/view_lambda_places_near_misses.iron` is accepted in the
three modes and runs clean: two objects for the two handles by every
route, one object where nothing is held while the change is made, a
captured handle and another object. `for_val_lambda_changes_parameter`
moved from the missed traps to the reported ones (`traps.txt`) and left
`elide_parity_known.txt`. The generated area `viewlambdarun`
(`prog_fuzz_borrow_viewlambdarun`, seeds 1 to 300) draws the route (twelve:
those above, the bound lambda called in a lambda that is given to a
holder, the lambda that is the holder, that holder entered again, the
lambda called inside a lambda), how the two places are one (the same name, a `val` copy, a
global, a capture), which of the two holds the view, what the view is
of, and four near misses, all exact. (The near misses of a holder with
one handle given twice are drawn with a capture: #2687.) Of the 300
programs 185 read freed memory when built without the rule: the
compiler before this change accepts 172 of them, this one none; the
other 115 are accepted and run clean.
### A closure that calls a function parameter with places (#2697)

`func top(r, q) { r(func() { q(gs) }) }` with `top(hg, grow)`: `hg` holds
a view of `gs.items` while it runs what it is given, and `grow` adds to
the list behind its handle. What a closure gives to a function value was
listed without the arguments of the calls its body makes
(`lambda_givens`: "runs the parameter `q`"), so at the caller `grow`,
which changes nothing by itself, met no view. Three things close the
family; each only rejects programs that read freed memory, except what
is listed under "Rejected and clean" below.

- **The record on what is given** (`Given.with`, `Clash.given_with`). A
  call of a function parameter of the function walked that the body of
  the closure makes, itself (also in a lambda it wrote or bound, and
  through a `val` copy of the parameter) or through a callee
  (`ap1(q, o)`: the record of `ap1` placed in the closure, `param_sink`),
  is listed with its arguments as a record of #2666. The clash "gives
  this closure to what it was given for `r`" is made a second time with
  the record; the clash without it still says that the closure runs the
  parameter, and every reader but `given_placed` passes the one with the
  record over. Where a call names something for `q` (`givens_with`):
  a function by name is read as called with the arguments of the record
  placed through the call (`value_fn_placed` with the change sink), and
  each change is given on as a change the closure makes (`GIVEN_CHANGE`),
  which the rules of #2570 and #2645 compare with the view of the
  function named for `r`, or hand to the callers when `r`, the handle or
  both are parameters there; a parameter of the caller makes the clash
  the caller's, with the record as it says the arguments; a function it
  calls in turn because it was given it is followed the same way. Where
  the holder is named and what is given calls a parameter, the clash
  that waits for that parameter carries the record (`run_with`).
- **The holder named in the function, the parameter reached through a
  callee** (`func top(q) { hg(func() { ap1(q, gs) }) }`, `top(grow)`):
  the views a callee holds around a lambda are in force in the first
  walk only, and the record of a callee that calls a parameter of the
  function walked was put against the views that are held only in the
  second (`call_record_meets`). It is put in the first walk too when the
  call is written in a lambda.
- **A closure handed on inside a closure a holder runs**
  (`gs.h0(func() { t1(ap0, func() { gs.more() }) })` with `func t1(r, q)
  { r(q) }`): a lambda given for a parameter the callee hands to a
  function value was read under the views that are read after the call
  and those the callee holds, and not under the views held around the
  lambda the call is written in (`start_call`). They are held in it now,
  when the callee may let a function value run the lambda before it
  returns (`value_may_run_given`): it gives the parameter to a function
  value read out of storage, or to a parameter for which this call gives
  a lambda, a parameter of the function walked or a function that calls
  what it is given there, hands it to a function value in turn or runs
  function values read out of storage; or the callee itself runs function
  values read out of storage (it may have put the lambda there). A callee
  that only keeps the lambda (`keep(func() { gs.more() })`,
  `t1(keep, ...)`), or hands it to a function that does nothing with it
  (`t1(never, ...)`), runs it after the holder returned, if ever: the
  views around are not held in it. A kept lambda that the closure of the
  holder then runs (`run_kept()` in that closure) is the call of a
  function that runs function values of an origin the code does not show,
  which was rejected under a view before.

A handle that has no name where the function is named for the parameter
(read out of a field or an element) makes the change one "behind a
handle" (`Given.far`), as a change written in the closure is.

**A lambda for the function the closure calls, and a bound lambda in
between** (the two programs that were left to #2677). Where a call names
a lambda for `q` (`top(hg, func(o) { o.more() })`, also bound to a
`val`), `givens_with` reads it as #2677 reads a lambda that is run with
places: its parameters stand for the arguments of the record, placed
through the call (`subst_push`), and `lambda_givens` lists what its body
changes then, each a change the closure makes. The closure that calls a
lambda the function bound, which calls the parameter with its own
(`val k = func(h) { q(h) }`, `r(func() { k(gs) })`): the scan of what a
closure gives (`given_scan_visit`) enters a bound lambda that is called
by its name with places, with its parameters standing for them, so the
call `q(h)` is recorded as `q(gs)`.

**Not closed.**

- *The closure gives a lambda that calls the parameter to a helper*
  (`r(func() { ap1(func(h) { q(h) }, o) })`, also with the lambda bound
  first): the scan enters a bound lambda that is called by its name, not
  one that is an argument of a call (#2911; main accepts it too).
- *A handle read out of a field* behind which the view is held
  (`r(func() { q(d.shop) })`, `r(func() { grow(d.shop) })` with the
  holder's view under a global handle that `d.shop` is too): accepted,
  on main as well, with the function named in the closure or given. What
  the closure changes there is behind some handle of the type
  (`ROOT_BEHIND`), and `given_placed` drops such a change where the
  caller names the holder. Comparing it with the holder's view as the
  rule of #2646 does rejects these, and with them every near miss whose
  function changes through a function it gives by name: such a function
  carries the same "behind some handle" change beside the one its record
  places, and nothing says that the two are one change (#2909).

**Rejected and clean** (#2732; each is an over-rejection; 332 of the 15,312
programs of the second probing round are accepted by the compiler before
this change, rejected now and run clean):

- A nested closure that calls the parameter counts as run when the
  closure around it is given to a function parameter, whatever the
  nested one is given to (`r(func() { keep(func() { q(gs) }) })`, and
  `r(func() { r2(func() { q(gs) }) })` with a function for `r2` that
  runs nothing: rejected as they are with `grow(gs)` written there); and
  when it reaches the parameter through a callee under a holder the
  function names (`gs.h0(func() { t1(keep, func() { ap1(q, gs) }) })`:
  the scan of `lambda_givens` reads every lambda in the body; with
  `q(gs)` written there it is accepted).
- A function parameter that a closure is handed to may run it:
  `hg(func() { t1(aa, func() { ap1(grow, gs) }) })` is rejected in the
  function whatever the caller names for `aa`.
- A holder named in a closure that is itself given to a function
  parameter (`r(func() { gs.h0(func() { t1(ap0, func() { q(gs) }) }) })`):
  the call of `q` is rejected there, also when the caller names a
  function that only reads. No clash is handed to the callers from a
  closure nested this deep.
- A recursive function that swaps two function parameters, with the call
  through a callee (`top(p, q, a, n - 1)` ... `a.h0(func() { ap1(q, a) })`):
  rejected when either function changes, as the form with `q(a)` was.

**Tests.** `tests/compile_fail/borrow/view_read_by_closure_calling_parameter_*.iron`
(22; `*_given_a_lambda` is the first program above),
`view_read_by_closure_calling_bound_lambda_that_calls_parameter.iron` and `view_read_by_closure_handed_on_in_closure_*.iron` (14): each
E0377 in the three modes and a read of freed memory when built without
the rule (`borrow_view_read_memcheck.sh`); the compiler before this
change accepts 34 of the 37, the three with a closure that is kept and
run under the view (`*_kept_and_run`, `*_kept_then_run_inside`,
`*_handed_to_keeper_that_runs`) guard the test of who may run a closure.
`borrow_accept/view_closure_near_misses.iron` is accepted in the three
modes and runs clean; it holds the closures that are only kept. The generated area
`viewclosure` (`prog_fuzz_borrow_viewclosure`, seeds 1 to 300) draws what
the view is of, nine ways the closure reaches the call (one through a
lambda the function bound), the holder named by the caller or in the
function, three kinds of handle, five ways the functions and the handle
are named or handed on, the function that changes named or written as a
lambda where it is given, two kinds of function that changes and six
near misses. Of the 300 programs 161 are rejected and read freed memory
when built without the rule, and 139 are accepted and run clean. The near
misses with another object that the "may" rule of #2646 rejects are
drawn as rejected programs that run clean (`g.stale_only`; the end of
`area_viewclosure` lists them).

### The initializer of a global is read by the view rules (#2639)

A global with an initializer is a unit of the checker (`decl_is_unit` in
`borrow.c`, the stamp `global <name>`), and the operand rule and the
thread rule read it. The view check (`iron_view_check`) and the
structural rule (`iron_borrow_rule_structural`) started from function and
method declarations only, so code written in an initializer was held to
none of the view rules: `val f: func() -> String = func() -> String { val
v = xs.view(); grow(); return v[0].upper() }` was accepted in every mode
and read the buffer the list had left, and so were a view kept in a
tuple, a list, an optional or the payload of a generic enum by such a
lambda, and a list literal of views in the initializer itself (its C did
not compile). #2608 is the same absence for a call written in the
initializer. #2640 made a global whose initializer holds a lambda a root
of the view check (E0369 and E0370 in the lambda); what follows is the
rest.

**The view check** reads an initializer without a lambda too, and the
values written around the lambdas of one that has some (`check_flow` with
the declaration as the root, `typepos_visit` over the initializer outside
its lambdas): `val n: Int = use([xs.view()].len())` is E0369. E0369 and
E0370 are errors of every build there as in a function.

**The structural rule** takes the declaration of a global as a root. It
has no parameter and no receiver (`decl_params`), so no place in it is
one a caller names: every hold is compared where it is, and nothing is
handed on as a clash. The view round (`view_round`) reads the same flow.
A lambda in the initializer is walked where it is written, with the
holds it makes itself, as a lambda that is kept is in a function. Like
every borrow rule it reports where the checker is on: an initializer
carries no marker, so E0377 in it is an error under `--borrow-check=on`,
`strict` and the package setting, and a stamp `unverified` otherwise.
An initializer is analyzed on every run (the result cache keeps
functions), so nothing about the cache changes.

**A call of a global `val` bound to a lambda.** `held_lambda` in
`borrow_operands.c` answers "the lambda a `val` was declared with" for
the operand rule, which reads the body of such a lambda where it is
called and leaves it out of the function's own list of changes, because
"its body is read where it is written when the function's own changes
are listed". That holds for a local `val`. A global's lambda is written
in no function, so its changes were in no list: the write table, and
`iron_borrow_operand_runs_unknown` with it, said that `f()` changes
nothing, and a view or a loop held across the call was accepted
(`val v = xs.view(); f(); v[0]` with `val f = func() { grow() }` at the
top level read freed memory). For the list of the function that calls
it, a call of a global's lambda is now a function value read out of
storage as well (`node_changes`), as a call of a global `val` bound to
a named function and of a global `var` already was, and as
`iron_borrow_function_value` and manual 6.9.7 say of a global. What
such a value may change is every place but a local nothing else refers
to ("A view against an interface, a stored function value and a
function given beside it"). The body is still read where the lambda is
called or given, as before: every rejection main made stands.

The first patch for this answered NULL from `held_lambda` for a global,
which made the call a stored function value and nothing else. Over the
4,431 programs written to probe this change that lost 23 rejections of
main (a loop over a list behind a global handle against a global
lambda that changes it, which then only stopped at run time; a marked
function that calls a global lambda, in the default mode) and rejected
92 correct programs main accepts (a part of a global given to a global
lambda as an argument, one of them in a default build). Keeping the
reading and adding the change to the list has neither.

The view check's own reading of a lambda where it is called
(`known_lambda` in `view_check.c`) is unchanged: it reads the body of a
global's lambda at the call for E0370, which compares names.
`compile_fail/global_lambda_calls_itself_under_view` keeps the call of a
global inside its own lambda (a program that is E0345) from sending that
flow back into the lambda it is running.

The guard is the list of lambdas being read at their call (`invoking` in
`view_check.c`): one of them is not read again inside its own body. The
structural rule's view round reads the same flow from the declaration,
and without the guard it did not come to an end on that fixture.

**Memory of lambdas called inside lambdas.** The flow reads a lambda
where it is called as a loop (`iron_flow_invoke_lambda`), and a lambda
that changes what the pass before it saw is read again, so the time
doubles with each level of lambdas called inside lambdas under a live
view (noted in #2085). Every state of every pass was kept in the one
arena of the flow until the function had been read, so the memory
doubled too: 330 MB at 14 levels and 3.9 GB at 18, in a function body
on main and, once an initializer is read as one, in a global. A reading
now has an arena of its own, which is freed when the lambda is read
(`iron_flow_set_rehome`). Only the caller's state outlives it; the sets
of the view check are immutable and an older value cannot refer to a
newer one, so the values of the freed arena are at the front of each
set, and `view_rehome` copies those into the arena now in force, each
once, so that sets which shared them still do (`Fact.home` says which
arena a value is in). 11 MB at 18 levels; the verdicts and the C of the
repository are the same. The pointer rule's flow (`borrow_loans.c`)
sets no such function and reads as before.
`test_view_lambda_depth_memory` compares the peak at 9 and at 12 levels,
for a lambda bound to a `val` and one written as an argument, in a
global and in a function; with main's compiler the function half fails
(16 MB against 82 MB).

**What it rejects that is correct.** A function that holds a view of a
global list, or loops over one, while it calls a global `val` bound to a
lambda that does not change that list: the "may" fact of every function
value read out of storage, and what main already answered when the
global is bound to a named function. Name the function (`func`), or read
what is needed from the view before the call. No program of the
repository changed its verdict (below); reading the lambda of a global
`val` where it is called, as a named function is read, would accept
these and needs the lambda in the effect tables and in the cache key of
its callers (#2692).

**Unchanged, and wrong.** The operand rule reads the body of a global's
lambda as the body of the `val` that holds it, and reports a change
made in the lambda behind a handle as a change of the `val` that is
lent to the call: `val reset: func() -> Void = func() { h.list = [] }`
with `h` a global `shared` handle is E0377 by itself with the checker
on, on main and here, a correct program
(`accept/closures/global_handler_table`, listed in
`conventional/known.txt` against #1540). The same report is what
rejects a loop over a list behind a global handle against such a
lambda, so it is not taken away without a rule for that loop (#2582).

**Not done here.** The pointer rules (B1, B2: `borrow_loans.c`,
`borrow_consume.c`) still return for an initializer (#2340, item 3).
A view captured by a lambda that a lambda
in the initializer returns is not E0369 there, because the capture
analysis does not walk an initializer (#2685; its C does not compile
today). A loop over a global list, or an element lent, against a global
`val` function value that changes the list is accepted and stopped at
run time, as for the named form on main (#2582).

**The programs of #2608.** `test_view_global_calls` writes out the 98
programs of that issue and its comments, each with a twin that has the
global moved to the start of `main`, and holds every mode to "accepted
exactly when the twin is": 95 are rejected (93 `E0377` with the checker
on and strict, 2 `E0370` in every mode; 16 of them by the rule of #2570,
which reads an initializer now that it is a root), 3 are the loans of
#2340 (listed: `E0376` in `main`, accepted in the initializer, stopped
at run time).

**Tests.** `tests/integration/view_global/shapes.iron` (E0369 and E0370
on each marked line, in the three modes) and `held.iron` (E0377 on each
marked line with the checker on and strict, accepted with it off), by
`test_view_global_positions`; `conventional/reject/closures/global_handler_*`
and `loop_calls_global_handler_that_grows_list`, and the correct
`accept/closures/global_handler_table`. The generator area `viewglobal`
(`prog_fuzz_borrow_viewglobal`, seeds 1-300 under valgrind) draws where
the code is (a lambda bound to a `val` or a `var`, in a list, a field,
the result of a lambda, an argument of a call; the initializer itself; a
function that calls a global lambda; a lambda that returns a view), the mistake (a callee grows the
list, a change by name, a view kept in a container, a loop) and the near
misses, which are exact.

### A pointer into the value of an interface place (#2124)

A method called on a place of interface type runs on the value the place
holds, where it is: `self` in `func cell() -> *Cell { return self.c }` is
that storage, and the pointer it returns points into it. The storage ends
when the place takes another value (manual 6.4; at run time the payload
generation of #2105 ends there and a later read stops with `stale pointer
dereference`). B1 had no origin for it: the result of `sh.cell()` borrowed
from the variable `sh`, which lives on, so `val p = sh.cell(); sh = other;
p.v` was accepted in every mode, and 18 of the 20 programs of
`tests/integration/iface_payload_pointer` that stop were accepted.

**The origin.** Each place of interface type that a function hands to a
callee by reference (the receiver of a method, a `var` argument) gets one
more column in the loan model, the value the place holds
(`watch_payload`, `borrow_loans.c`). The argument owns it beside the
column of its variable (`arg_sets`), so whatever the callee's summary
lets flow out of that argument carries it: the result, a pointer stored
through another parameter (`keep(hub, sh)`), a pointer left in a `var`
parameter. A part of what the call returned holds what the result holds
(`sh.wrapped().p`, `sh.both()[0]`, the address of `sh.cell().sub`): a
field or an element of a call's result used to hold nothing (`loans_of`).
Two expressions that name one place share one column: the same
root and the same steps, with the same literal index where an element is
named (`arr[0]` and `arr[1]` are two places; `arr[i]` is one place for
every `i`). Nothing is inferred from the column: a summary speaks of the
parameter, and each caller makes the column for its own place.

**What ends it.** The changes of a statement or of an expression are the
ones B3 already computes for operands in use (`node_changes`,
`callee_changes`, the lists of `iron_borrow_structural_writes_of`); the
payload watch (`iron_payload_watch_node`, `borrow_operands.c`) reads them
for the watched places and B1 ends the columns they hit
(`end_payloads`, reason `IRON_LOAN_END_PAYLOAD`). A change ends the value
of a place when it writes:

| the change | example | ends |
|---|---|---|
| the place | `sh = mk(3)`, `h.a = Square(1, 2)`, `arr[0] = v`, `sh.take()` for an optional | the place |
| a place it is a part of | `h = Holder(5, 6)` for `h.a`; `arr = [a, b]` for `arr[0]` | the part |
| an inline array or bounded vector of interface values, by a method that moves elements | `reverse()`, `sort()`, `clear()`, `pop()`; `remove(k)` and `insert(k, v)` end the elements at `k` and after when `k` is a literal and every element otherwise; `set(i, v)` one element; `push` none | those elements |
| the same, by a callee | `swap_in(sh)` with `func swap_in(var s: Shape) { s = mk(3) }`; a function that assigns the global; a method that assigns the field of `self` the place is (`h.turn()`) | the place, when the callee's list says it writes it or a place around it |
| by a function value | a lambda written at the call or bound to a `val` is read like a callee; any other function value that is run may write every place a function value can reach (the `UNKNOWN` change of B3) | as for B3 |
| through another name | `q.a = v` where `q` may be the same object as `h` (two handles of one type), `free h` | the places behind a handle of that type |
| through a view | `v[0] = x` with `v` a `ViewMut`: an element of any inline array or bounded vector of that element type the place lies in (which array the view is of is not in the path); with `val v = arr.view_mut()` and literal indices, only that element | those elements |
| the end of the storage | the block of the variable ends, the object is freed | already rejected before (#2105 fixtures `stops_block_end`, `stops_heap_freed`) |

A change *inside* the value does not end it: `sh.grow(5)` whose method
assigns a field of `self` leaves the place with its value, and the
pointer reads what the field holds now. The list of an interface
signature says of its receiver only that some implementation may write
it somewhere, which is a change for B3 and is not one here; so for a call
through an interface the watch reads the implementations the program
has, one by one (`payload_node`), and keeps the signature's own list when
the signature has a default body.

The read after the change is `E0376` with the place and the cause:
"`p` is used after `sh` was assigned: it points into the value `sh` held
before", "after `swap_in` may have replaced the value of `sh`, which it
points into", "after the value `h.a` is a part of was assigned", and for a
`var` parameter that still holds such a pointer when the function returns,
the message of a pointer left in the caller's storage.

**Operands.** An operation reads its operands in order and uses them
after the last one was evaluated, so a pointer that is good where it is
read may be dead where it is used. `stale_operands` looks at the operands
of a call (the function value that is called is one), a construction, an
array literal, an interpolated string, a binary operation and a
subscript:

- an operand that is no binding and carries such a pointer
  (`show(sh.cell(), bump(sh))`, `show(sh.wrapped().p, bump(sh))`): a
  later operand, or the call itself (a callee that replaces its own `var`
  argument before reading the pointer it was given beside it), that ends
  the place is reported at the operand. An array literal and an enum
  value written as the operand carry what their elements carry
  (`first([sh.cell()], bump(sh))`, `shove(Ev.A(sh.cell()), bump(sh))`:
  the node of such a literal has no type of its own, `operand_carries`);
- a lambda written as an *earlier* operand of a call runs, if the callee
  runs it, while the callee holds the pointer a later operand made:
  `run_then_show(func() { sh = mk(3) }, sh.cell())`. Its body is read for
  the places the operand points into, as a later operand is;
- a binding, or a part of one (`show(p, bump(sh))`, `show_sub(p.sub,
  bump(sh))`, `Wrap(p, bump(sh))`, `g(bump(sh))` with `g` a closure that
  holds the pointer): the read was good, and the row lost the value while
  a later operand ran (the end recorded for the row lies inside that
  operand): a use, at the operand. The binding is also looked for inside
  what is built from it there (`bound_stale_read`): an element of an
  array literal, the payload of an enum value, an argument of a
  construction or of a call whose result takes it (`first([p], bump(sh))`,
  `show_wrap(Wrap(p, 1), bump(sh))`, `show(same(p), bump(sh))`);
- a value read through such a pointer where it is: a list
  (`count(sh.cell().marks, bump(sh))`, `p.marks[bump(sh) - 1]`), a map,
  and an object, a tuple or an enum that owns one (`show_sub(sh.cell().sub,
  bump(sh))`, `p.sub.add(bump(sh))`; `read_in_place`). It holds what the
  pointer holds. A number, a string and an object of plain fields are
  copied where they are read and hold nothing (a method of such an
  object reached through a pointer is `readonly` and runs on the copy);
- the list a `for` loop goes through (`for m in sh.cell().marks { sh =
  mk(3) }`, `for c in [p, p] { sh = mk(3) }`): the body is what runs
  after it.

A function with no bindings at all used to skip B1; it runs when the
function hands a place of interface type to a call
(`hands_interface_place`), and when it lends an element of a growable
list to a call (#2754, below).

**A closure made after the change** takes a copy of what it mentions: a
binding whose value of an interface place is gone is read where the
lambda is written.

**Exactness.** Every rejection is of a read after a change that the lists
say may happen, the same "may" facts as B3: a conditional assignment
counts. Known over-rejections: `pop()` of a bounded vector ends every
element though only the last one goes (which one is last is not known),
`remove(i)` with a computed `i` likewise, a pointer stored by a call
and repaired by a later call (the `store_adds` gap that exists for every
stored pointer), and a callee given the pointer and the place together
that reads the pointer only before it replaces the place
(`use_then_swap(sh.cell(), sh)`: in which order the callee does the two
is not in its list), a write through a view of another array of the same
element type, and `m.put(k, v)` after `m.get(k).cell()` on a map of
interface values (the run does not stop there; #2281). A callee that only
changes the value from inside through its `var` parameter (`func gr(var
s: Shape) { s.grow(1) }`: its list says "writes `s`" for the call through
the interface, as B3 needs) and a callee that assigns another literal
element of a `var` array parameter end the place too (#2281).

**Not followed** (accepted, and stopped at run time by the check of
#2105; #2278): a pointer that reaches the function as the result or the
effect of *another* function that made it. A getter of a concrete object
(`func get() -> *Cell { return self.a.cell() }`, then `h.a = v`), a
function that returns into the value of a global, a pointer one method
keeps in a field of `self` and another reads after a third replaced the
interface field, and an interface value inside the value that a method
of the value replaces (`ptr_iface_payload_getter`, `_global_result`,
`_kept_in_self`, `_nested` in `tests/integration/v4/regressions`,
`missed` in `traps.txt` and listed in `elide_parity_known.txt`). The
missing fact is an entry of a summary: "the result points into the value
of the place `<root>.<steps>`". Two more of the same kind: an element a
callee assigns through a view parameter (`_view_callee`: what a callee
writes through a view is not in its list of changes), and a place in a
`shared` object whose only handle is assigned (`_shared_holder`: the last
handle of an object whose type holds an interface value is not followed,
the gap of the B1 row of "Not followed"). Three more routes of this rule
(#2340): an element assigned through a view that is not bound
(`arr.view_mut()[0] = v`: the target is a part of a call's result, which
gives no change; `_view_unbound`), a `defer` of the callee that assigns
its `var` parameter after the result was made (`_callee_defer`), and the
initializer of a global, on which the loan rules do not run
(`_global_initializer`). Two that are not of this rule and are open for
every pointer: a closure made before the pointer is stored in the `var`
it captures (#2338, `_closure_stored_later`) and a task that reads the
pointer after the function ended what it points into (#2339,
`_task_reads`). And one of B3: a loop over a list behind the pointer
whose body calls a method of the value that replaces the object the list
is in (#2341, `for_list_behind_iface_pointer_replaced_inside`). A receiver replaced while its own method
runs is the B3 gap of the table below (the four `receiver_*` programs of
`iface_payload_pointer`), not this rule.

**Tests.** `tests/compile_fail/borrow/payload_*.iron` (49 programs, one
`E0376` each, the same in the three modes), the accepted near misses of
`tests/integration/borrow_accept/payload_near_misses.iron` (another
field, another element, `push` and a later `remove`, the pointer made
again, a write inside the value, a read before the change, an operand
used before the later one runs, a bound pointer beside an operand that
assigns another place, another element written through a view, a closure
made while the pointer is good) and of `payload_operand_near_misses.iron`
(literals, constructions, calls and lambdas beside a change of another
place, a write inside the value by a lambda, an object of plain fields
and a number read through the pointer), the 20 `stops_*` programs of
`iface_payload_pointer` (all rejected now; the 11 `runs_*` accepted), and
the generator area `ifacepay` of `prog_fuzz.py borrow`
(`tests/fuzz/pf_borrow_areas.py`, drawn only when `PF_BORROW_AREAS` names
it; `prog_fuzz_borrow_ifacepay` runs it): six kinds of place, eight ways the
pointer is made (an operand as it is, in an array literal, an enum value or
a construction, through a call, or beside a lambda written as an earlier
operand), eleven changes and four near misses, flat, in a block, in a
loop and under a condition, the read in place or in a closure made after, each program built and run so that an
accepted stop and a rejected clean run both fail.

### A StringBuilder is changed under a copy of its bytes or a view of its buffer (#2344)

A `StringBuilder` (`string.iron`) is three numbers where it lies: the
address of its buffer, a length and a capacity. Every method that adds to
it may move the buffer (`iron_sb_grow` is a `realloc`), `finish()` gives
the buffer to the String it returns, and a builder that is given another
value gives it back (its `drop`). Two things are left with the old
address, and neither was seen:

- the variable of a `for` loop over what the builder is stored in, which
  is the bytes of the element (#1538);
- a view of the builder: `sb.bytes()`, `sb.spare(n)` (#2228 pinned it as
  the gap `builder_bytes`).

The program of the issue (`for r in rows { more(); r.sb.bytes() }` with
`more` adding to `rows[0].sb`) was accepted in every mode and read freed
memory. Three facts were missing, and each is now stated where the rules
already ask for it:

**A builder owns memory.** `gives_back` (`borrow_structural.c`) walked
the fields of an object, and those of a builder are `Int`. It is true for
a builder now, so a builder or an element that holds one that is assigned
is a change the loop minds (`rows[0].sb = StringBuilder.new()`,
`rows[0] = Row(3)` with a `Row` of a builder and a number), and a loop
over an array of fixed size or a bounded vector of such elements is held
at all (`Hold.fixed`).

**A builder that is changed is an Effect.** `Effect.builder`: the place
of a builder that the function adds to, gives room, empties or finishes
(`is_builder_change`: the methods E0370 takes to change a builder that is
named, `view_check.c`; `len()`, `bytes()` and `commit(n)` move nothing).
It is an `inside` effect, as a map that is added to: it moves nothing a
hold on a list is over. It is kept for every place the callers can name,
a global builder included, as the text of a String is (a view of it is
held wherever it is). `element_change` takes it as it takes a list
stored in the element: under the element of the held loop and not behind
a list stored in that element. So it is E0377 in the body of the loop on
every build, and through a function, a method, a `var` parameter, a
closure a callee runs, a `drop` block and a clash with the checker, with
no code of its own.

**A view of a builder has a hold.** `VIEW_OF_BUILDER` (`view_origin_of`
follows `bytes()` and `spare(n)` to the builder, `view_source_hold`).
`view_hit`: the builder at the same place is changed (which element is
not asked); it, or anything it is in, is replaced; a list on the way to it
loses the element it is in (`owns`). It has no inner list
(`view_inner`): the buffer is the builder's own, so the list the builder
is stored in may grow, which moves the builder and not what the view
reads (`builder_near_misses.iron`). No view is taken through a `shared`
handle (E0370), so there is no builder "behind some handle" to hold.

**The rule for the loop variable** (`borrow_operands.c`, #2135) reads
the changes of code whose body the rule above does not read: a method
called through an interface, a function value read out of storage, a
function of a library stub. Its `owns_memory` is the twin of
`gives_back` and said no for a builder as well, in two places: a loop
whose elements own nothing else was not held (`note_loop`), and a change
whose place is a builder was passed over as "a number written into the
element" (`view_sink`). Both ask `builder_part` now, and the assignment
of a place that holds a builder and owns nothing else is listed as a
change (`node_changes`), which it was not.

`owns_memory` itself is left as it is, on purpose: it also decides
whether an operand is held by value while the operands after it are
evaluated, and a value with a builder in it is never copied. It is lent
where it lies and the callee reads the builder that is there when it
starts (`show(rows[0], grow())` with `grow` adding to `rows[0].sb` runs
clean). Holding such operands would reject correct programs.

**A value that holds a builder is lent, and its function may be given
the builder under two names.** A parameter passed by value was "the
callee's own copy" to `effect_root`, so nothing the callee held of it
(a view, a loop) was compared with what the callee changes under
another name. That is right for a value that is copied and wrong for
one that holds a builder (`lends_builder`: a builder, or an object, an
optional, a tuple, an array or a list that holds one), which is never
copied: `read(sb: StringBuilder)` called as `read(out)` takes
`sb.bytes()`, calls a function that adds to the global `out` and reads
the bytes of the buffer that was given back; `walk(rs: [Row])` called
as `walk(rows)` loops over `rs` while a function it calls adds to
`rows[0].sb`; `append(var dst, src)` called as `append(out, out)`;
`g.absorb(g)`. Such a parameter is a root the callers can name now, so
the hold and the change meet at the call as a clash (`cannot call
`read` here: it changes `out` while a view of it that it holds is in
use`), as they do for a `var` parameter and a view.

That rule reads the body of the callee. Where it cannot, the operand
rule (`borrow_operands.c`) answers, and it had the same two blind spots:

- a list lent to a call that is running and changes an element under it
  was "harmless for elements that own no memory" (`steps_meet`), which
  asks `builder_part` as well now (the loop of the callee over its
  parameter, with the change made by a method called through an
  interface);
- a builder, an object or an array of fixed size that holds one and owns
  nothing else was not held for the call at all (`hold_of`, `lent`). It
  is now, as a value that owns a list is. This is what rejects a function
  value or a lambda that views its parameter and changes the builder
  under the global's name (`val read = func(r: Row) { ... }` called as
  `read(rows[0])`), a function that gives its parameter on to the
  function it was given (`apply(rows[0], show)`), a loop of the callee
  over an array of fixed size whose body calls a function value (found by
  the generator area, seed 139), and a view that is never bound
  (`g.sb.push_bytes(p.sb.bytes())` in a function that was lent `g`).

The operand rule knows nothing of the order inside the callee and takes
a function value to change whatever it can reach, so it rejects programs
that run clean, as it does for a value that owns a list (#1540): a
function that changes what it was lent and reads its parameter only
afterwards; a function value given a global value that holds a builder
(`f(g)`, whatever `f` is); a `var` parameter or `self` given on by value
to a function that changes a global of the same type (`remember(a)` with
`last.sb` changed: `a` may be `last`). A probing pass wrote these and
tried the narrower rule (hold only what holds an array the callee can
loop over): it accepts them, and with them the four programs above,
which read freed memory. The help of the error no longer offers a copy
that a value with a builder does not have.

Evidence: 20 fixtures `for_element_builder*` and
`for_element_by_builder_*` and 16 `view_read_by_builder_*` in
`tests/compile_fail/borrow`: each was accepted in the three modes before,
is E0377 and nothing else in the three now (the three whose change is in
the body of the loop on every build), and reads or writes freed memory
when it is built without the rule (`borrow_for_element_memcheck.sh`,
which lists them as not kept, and `borrow_view_read_memcheck.sh`);
`borrow_accept/builder_near_misses.iron` (a builder that is no part of
what the loop is over, as a global, a local, a `var` parameter and a
field of another object; another list's element; a loop over indices; a
builder behind a list stored in the element; an operand lent where it
lies; a view read before the call and taken again after it; the list
around the builder growing; `spare` and `commit`; `finish` after the
loop) and `builder_lent_near_misses.iron` (a builder, an object and a
list lent by value while another builder or list is changed; two
builders given to one function; an object given to a method of another
object), accepted in the three modes and clean under valgrind in a debug
and a release build; and the generator area `builder` of
`prog_fuzz.py borrow` (`area_builder`, `prog_fuzz_borrow_builder`, drawn
only when `PF_BORROW_AREAS` names it): five places under a loop and three
under a view, ten changes, ten routes and six near misses, each program
built and run so that an accepted break, a break valgrind does not see
and a rejected or unclean near miss all fail.

Not closed:

- the routes the two rules do not follow, as for a list or a String: a
  view (not a loop) whose builder is changed by a method called through
  an interface or by a function value read out of storage, and a callee
  without a body that states nothing;
- a function value read out of a field that changes the builder of an
  element of a list behind `self`, a `var` parameter, a pointer or a
  handle (#1740). The generated code keeps the element for the round,
  and pins the buffer of a builder in it since #2539: that program is
  accepted and stops where the builder would move its buffer
  (`borrow_for_element_gaps/function_value_holds_builder.iron`);
- a loop the rule for what a loop cannot read (#2135) does not hold,
  with the builder of an element changed by a method called through an
  interface or a function value: a loop over a list of the variable of
  an outer loop (`for d in deep { for r in d.items`,
  `inner_loop_holds_builder.iron`). With a String in the element it runs
  clean, because the round keeps it; the buffer of a builder is pinned
  (#2539), so it is accepted and stops. (The second such loop,
  over a view of the list made in the header, `for r in rows.view()`, is
  the loop over the list since #2376 and is rejected:
  `for_element_by_builder_interface_header_view.iron`);
- a library cannot be built from a source that names `StringBuilder`
  today, so the stub route is tested with the same change lists through
  an interface and a function value, and not with a stub.

### A loop over a view of a list is the loop over the list (#2357)

#2204 gave a view a name for the checker. The generated code still knew a
loop over a view as a loop over a pointer and a count: it pinned nothing,
and it noted no element for its variable (`for_element_note` returns for
a view). Two things followed, both for code the checker does not follow
(a function value read out of a field, #1740):

- a list that grew, lost elements or was replaced under `for x in
  self.xs.view()` was read in the buffer it had left or at elements it
  had dropped, accepted with `strict`, with no stop at run time (a loop
  over `self.xs` stops at its pin);
- the element the variable is a copy of was not noted, so what is taken
  on that element for a loop over a list had nothing to be taken on; and
  the keep for the round (#2287) cannot hold the place of a part that is
  an interface value or an enum whose copy is not a count (#2326), since
  a hold is an address and an address in a buffer nothing pins can come
  to hold a value of another type.

`for_view_list` (`hir_to_lir.c`) gives the loop its list: for an iterable
that is `xs.view()`, `xs.view_mut()` or `.as_view()` of the latter, with
`xs` a growable list whose elements are not interface values, the loop is
lowered with `xs` as its source. `xs` is evaluated once, as the receiver
of `view()` was. A view made there is the buffer and the count of the
list at that moment, which is what the loop over the list takes, so both
read the same elements: the generated C of the two loops is the same,
byte for byte (`tests/integration/for_view_of_list.sh` compares them).
No rule of the checker changes: it reads the program before this.

Left as views, on purpose:

- a list of interface values: it is stored by implementor and its own
  loop reads it in another order, and it has no view (E0220, #2203);
- an array of fixed size and a bounded vector: a loop over one reads a
  copy of its own (#2136), a view reads the elements in place;
- a `heap` list (`val h = heap [1, 2]`, also in an arena): the binding
  has the type of the list and is a handle to it, and a loop over the
  handle does not build (#2393). `for_view_list` reads that off the
  binding (the value of the allocation, or a slot typed as a pointer);
- a view that is not made in the loop header: a slice (but see below
  for one made in the header), a `val` bound to
  a view, a view parameter, the result of a call. The code has no list
  to pin: the view may be of a list, of an array inside an object or of
  a payload, and of a buffer the list has left since. Pinning the bytes
  the view covers was looked at and not done: a stop at every free of a
  block that holds pinned bytes needs the size of the block where it is
  freed, which the lists know and the cells of objects, the payloads and
  the aligned blocks do not give in one place.

What it changes in the repository: see the PR of #2357 for the count
(`compare_compiler_output.sh`, the three modes). No `check` result
changes. A program that was accepted and now stops is one whose list
grows past its capacity, loses elements, takes an element in the middle
or is freed under a loop over a view of it. Most of them read freed
memory before. Some did not: a list of numbers that is popped or
cleared, or a list that takes an element within its capacity, leaves the
bytes the view covers where they are, and the loop went on over elements
the list no longer had, or met one twice. The pin does not tell these
apart, for the view as for the list: it is the run-time rule of the loop
over the list (#734), and a view whose list changes is an error where
the checker sees it (E0370).

Evidence: `test_for_view_of_list` (the same C for
`for_view_of_list/same_as_list.iron` and `holds_interface.iron`, the
program of the issue; the accepted ones clean under valgrind in two
builds, `heap_list.iron` among them, which stays a view; `v4/regressions/for_view_list_{grown,popped,cleared,replaced}_by_function_value_panics.iron`
stop at the pin with no invalid read, where main's compiler accepts each
with `strict` and reads freed memory);
`compile_fail/borrow/for_element_by_view_grows.iron`, built without the
rule, stops at the pin where it read freed memory
(`borrow_for_element_memcheck.sh`).

The two gaps this section pinned (`view_bound_list_grows`, a loop over a
view bound to a `val`, and `view_slice_holds_interface`, a loop over a
slice) are rejected since #2376: a view that is not the loop itself is
held against a function value read out of storage.

**A slice made in the loop header (#2357, the decision of 2026-12-18).**
`for x in xs.view().slice(a, b)` (with `.view_mut()`, and `.as_view()`
before or after the slice) names its list as `for x in xs.view()` does,
and is lowered as the loop over `xs` from `a` to `b`: `for_view_list`
gives the two bounds beside the list, the loop evaluates the list, then
`a`, then `b`, as the slice of the view did, checks the range against
the count of the list with the check of `slice`
(`iron_view_check_range`, the same message), starts its index at `a` and
ends it at `b`. The check is before the pin, so that the pin of a loop
that changes no list is still removed (`prune_iter_pins` asks every call
between a pin and its end), and it is named among the calls that change
nothing (`runtime_reads_values`, `shared_change.c`). Everything else is
the loop over the list: the pin, the element noted for the variable, the
keep for the round and its holds, which go by the index.

Only where the bounds do nothing but read (`iron_for_header_slice`,
`view_check.c`, asked on the source and carried to the lowering in
`for_loop.header_slice`): a number, a name or a field (not a `pub` field
read through a getter) of type `Int`, `len()` of a list or a
view that is a name or a field, and `+`, `-`, `*`, `/`, `%` and the
unary minus of those. (Not `len()` of a String, nor a bit operation or a
conversion: such a loop stays a loop over the view.) Such a bound may stop the program and changes
nothing, so the list is, when the loop pins it, as the view found it. A
bound that calls a function could change the list after the view was
taken; that loop stays a loop over the view, as a slice of a slice does.
The two passes of the checker that know a view made in a loop header
(`header_view_list` in `borrow_operands.c`, `header_scan_visit` in
`borrow_structural.c`) ask the same function, so a loop is held as the
loop over the list exactly where it is compiled as one: a function value
of an origin the code does not show is accepted under it and stops at
the pin or finds the element kept, where the same loop was rejected as a
read of a view since #2376 and, in a default build, read freed memory.

One bounds check per round stays in such a loop where the loop over the
whole list has none (the index is proven below the second bound, not
below the count).

Evidence: `for_view_of_list/slice_of_list.iron` (the program of the
issue over a slice, an enum with a list payload matched, a recursive
enum, nested loops, the bound forms, `break`, `continue`, `return`, a
generic function; accepted in the three modes, clean under valgrind in
two builds, no slice of a view in its C; main's compiler rejects it with
`strict` and its default build has 31 invalid reads);
`v4/regressions/for_view_slice_{grown,popped,cleared,replaced}_by_function_value_panics.iron`
stop at the pin; `compile_fail/borrow/for_element_by_view_slice_arm.iron`
(the second program of the issue over a slice) and
`for_element_by_view_slice_grows.iron`, built without the rule, run
clean and stop at the pin (`borrow_for_element_memcheck.sh`);
`for_view_of_list/read_in_place.iron` keeps a slice with a bound that
calls a function and a slice of a slice as views, and
`compile_fail/borrow/view_read_by_function_value_loop_slice.iron` is
that first one, still rejected.

### An element reached through a view is held by the call that borrows it (#2747)

A call that is given the address of an element of a growable list (a `*T`
parameter, a `var` parameter, the receiver of a method the code names, a
part of a value that is lent and not copied) holds the list until it
returns (`start_call`, `element_lists`): a callee that adds to the list is
E0377, and at run time the list is pinned. The same element reached
through a view, `use(v[0])` with `val v = xs.view()` or with `v` a view
parameter, started no hold: `element_lists` looked for a growable list in
the path and the type of `v` is a view. A view pins nothing, so the callee
read its parameter in the buffer the list had left, accepted in every
mode, with no stop at run time.

Two things hold it now, and each covers what the other cannot name:

- **The list the view is a view of** (`element_lists`). `v[i]` with `v` a
  view is an element of what `view_list` says it is a view of, as it is for
  `place_of` since #2204, and the call holds that list as it holds `xs` for
  `xs[i]` (`HOLD_ELEMENT`): the same comparisons, the same messages, the
  same clash for the callers when the root is a parameter. A view
  parameter is held as a growable list of the caller's. This is exact for a
  view with one name and says nothing for one without (a `var` view that
  is assigned, the view parameter of a lambda).
- **The view itself** (`held_views` in `view_check.c`). For the flow of
  #2228 a call that borrows an operand reached through a view reads that
  view when it returns: after the call was asked about the views made
  before it (`ask_source`), the values the view may be are read
  (`read_view`), and the client is told `live(call, origin, held)` for the
  call itself. The second walk then holds those views at that call
  (`views_live_at`) and compares them with what the callee does as it
  compares a view that is read after the call: the callee's Effects, what
  it changes through an interface (`routed_changes`), a function it is
  given by name or as a lambda, a function this function was given and
  hands on (`Clash.runs`), and for a view parameter the clash that the
  call which gives the view places on its argument. A view expression that
  is no name (`xs.view().slice(0, 2)[0].poke()`) keeps its value in its
  slot until the call has run (`FnCtx.kept`); it was dropped where it was
  indexed. The report says so: "the view is taken here, and the call
  borrows an element of it until it returns" (`Hold.lent`).

**What a borrowed operand is** (`held_views`), for a place reached through
a view:

| The operand | Held when |
|---|---|
| a place whose address is taken for a pointer parameter (`use(v[0])`, `use(v[0].note)`) | always: an implicit address is a pointer whoever receives it |
| a place given to a `var` parameter or to a parameter whose value is lent and not copied | the structural rule says so (`Iron_ViewLive.holds`, `view_call_holds`, which asks `borrowed_place`, the test `start_call` makes for a list); for `T(...)` the parameters are those of the `init` |
| the receiver of a method (`v[0].poke()`, `m[0].items.push(e)`, `v[0].items.map(f)`) | always, also for a method of the library or of an interface: with the list by its name the rule of the operands holds those (#1522), and that rule does not follow a view |
| a call whose result can hold a pointer (`use(first(v[0]))`), or a field or an element of such a result (`use(mk(v[0]).p)`) | for each operand of the inner call that its summary says the result carries (`Iron_ViewLive.carries`, `view_call_carries`: `to_result`, and for an `init` what it keeps in `self`; yes also where the callee keeps the parameter in a global or in another parameter, or has a lambda that captures more than numbers and strings, since the pointer can come back in the result by a way `to_result` does not follow (`g.p = p` and `return g.p`, `val f = func() -> *T { return p }` and `return f()`); yes where no summary speaks: a function value, a method of the library other than `copy()`, a construction field by field). `carries_pointer` asks the type first: a result of numbers and strings holds nothing |
| a list or tuple literal, an enum value (`take([v[0], v[1]])`, `take(Carried.P(v[0]))`), or a field or an element of one (`use([first(v[0])][0])`) | for the elements that are themselves such operands: a literal holds what its elements hold. An element read by value is a copy |

A result that is made new (`xs.push(twin(v[0]))` with `twin` returning an
object it built) holds nothing: the summary of `twin` has no `p>result`.

**An assignment under a view.** `m[0].note = e` and `m[0].items[0] = e`
store where the view points after `e` was evaluated, so the view is read
by the assignment. The flow read it for `m[0] = e` only (the target is an
index of the view); a target deeper under the view is read now too
(`view_stmt`), for both readers: `m[0].note = xs.pop().note` is E0370 on
every build as `m[0] = xs.pop()` was, and `m[0].note = next()` with a
`next` that adds to `xs` is E0377 with the checker. This is the one change
of the always-on check, and it has the coarseness that check has for the
two statements `val s = e`, `m[0].note = s` (a method called on something
rooted at the name of the source counts as a change of it).

**What is stricter than the list by its name.** A callee that changes the
list through an interface under a pointer to an element is accepted with
the list named and stopped by the pin (`routed_changes` asks views only).
Through a view it is E0377: there is no pin to stop it. An object that
keeps the pointer and is used as an operand (`use(mk(xs[0]).p)`) is E0376
with the list named (#2754) and through a view.

**A pointer that outlives the call (decided on #2747: as for the list).**
The address of an element reached through a view is allowed only directly
as a call argument, on every build (E0330: `address_roots_in_growable_list`
in `typecheck.c` counts a view in the path as it counts a growable list;
`val p: *T = v[0]`, an element of a literal, the payload of an enum value,
a field of a construction, `return Keep(v[0])`). The type `View[T]` does
not say what the view is a view of, so a view of an array of fixed size is
refused too. And the pointer is lent to the call it is given to: the rule
of the lent element in `borrow_loans.c` (`is_element_step`, one column for
every such borrow, `settle_elements`, `stale_args`) takes an index of a
view for an index of a list, so what keeps the pointer after the call
returned is E0376 with the checker as it is for `xs[i]`: `val q =
first(v[0])`, `val k = mk(v[0])`, a tuple taken apart, a `for` over the
result, a `match` arm, a pointer the callee stored in another argument
that a later operand or statement reads. `use(first(v[0]))` is E0376 by
that rule and E0377 by the hold of the call, when `use` changes the list.
A part of a list literal or of a construction holds what the whole holds
(`loans_of`): `val item = [first(v[0])][0]` kept the lent pointer unseen,
by name too. With the rule of the result of a lending call (#2754, #2769)
a result that is used with no name is E0376 through a view as well
(`use(mk(v[0]).p)`).
Over the 6,650 `.iron` files of the repository the verdicts that changed
are those of the new fixtures and of seven fixtures of the first part
that these rules reject before or beside the hold of the call (two moved
to `v4-fail/regressions/view_element_address_*`, five to
`compile_fail/borrow/view_element_pointer_kept_*`), and one near miss
that was `show(first(v[1]))` is removed; over the 997 probe programs every
program newly rejected that was compared is rejected with the list by its
name as well. Fixtures: 6 `view_element_address_*` (E0330), 12
`view_element_pointer_kept_*` (E0376 in the three modes, an invalid read
without the hint, `borrow_view_read_memcheck.sh`), and
`loan_element_literal_bound` for the list by its name.

**Not closed.**

- What the rule of the operands in use holds for a list by its name and
  not through a view parameter (#2734): a value that is lent and not
  copied (`use(v[0].items)`, `use(v[0])` with an object that owns a list,
  an interface value), with `v` a view parameter of the function or of a
  lambda. Through a view the function makes it is held since #2427 (the
  rule names the element by the list the view is of). Also a receiver of a method of the library when the change gives
  the element another value where it sits or changes a list inside it,
  which a view of the outer list is not ended by. None of the last group
  reads freed memory: the inner list is pinned, or the value was copied.
- A default build: the rule is the checker's, as every rule of a view
  against a callee is.

**Coarse, as the rule for the list is.** The callee is not asked whether
it reads its parameter after the change, nor which element it was given:
`use(w[1])` with `w` a view of `xs[0].items` and a callee that adds to
`xs` is rejected, as `use(xs[0].items[1])` is.

**Tests.** `tests/integration/view_element_call/matrix.py`
(`test_view_element_call_matrix`): 5 ways a call borrows an element (and
the 3 lent ones of #2734, which are gaps for the three view parameters
only since #2427) by 12 ways the view is reached (a `val`, a
slice, a slice of a `val`, a `var` bound once, a `var` assigned on a
branch, a parameter, a parameter handed on, the result of a function, the
parameter of a lambda, and three views without a name) by 9 changes (the
list grown by the callee, by a function it calls, through an interface, by
a function given by name or as a lambda; the element replaced; the list
cleared; two near misses), 693 programs. Each is compared with the same
program with the list named: rejected there, it is rejected through the
view or is a listed gap with its issue; accepted through the view, its
default build runs clean under valgrind. With the compiler before the
change (`--expect-unheld`) 182 cells that are rejected now were accepted,
120 of them with an invalid read. 17 fixtures
`tests/compile_fail/borrow/view_read_by_call_element_*` and
`view_read_by_assign_target_*` (E0377 in the three modes;
`borrow_view_read_memcheck.sh` builds each without the hint and finds the
invalid read), three of
`tests/integration/v4-fail/2.15-scalars-views/view_target_*_after_resize`
(E0370 on every build), the near misses of
`borrow_accept/view_call_element_near_misses.iron` (another list changed,
the element given another value where it sits, a change after the call,
a view of an array of fixed size, a method of the library and an
assignment beside a function that changes another list, a result that is
made new, a copy of the element; accepted in the three modes, clean with leak checking in two
builds), and the area `viewcall` of the generated test
(`prog_fuzz_borrow_viewcall`): of seeds 1 to 300, 186 are breaks, which
the compiler before the change accepts and this one rejects. Three rounds
of probing by hand (about 1,000 programs) found the rows of the table above
beyond the first two; what they found and is not closed is in the list
above with its issue.

### The result of the call an element was lent to (#2754)

The address of an element of a growable list lives for the call it is
given to (manual 6.4). A callee that hands it back, by itself or inside
the value it returns, leaves the caller with a stale pointer:

```iron
func mk(p: *Holder) -> Keep { return Keep(p) }
func use(p: *Holder) {
    chg()                       // grows the global list
    println(p.note.upper())
}
func main() {
    use(mk(xs[0]).p)
}
```

This was accepted in the three modes and read freed memory in a default
build. There were three causes, two in the checker and one in the
generated code.

**The checker read only one shape.** `stale_args` looked at an argument
that was itself a call returning a pointer (`show(pass(xs[0]))`). A part
of a result (`mk(xs[0]).p`, `mkl(xs[0])[0]`), a result given on by value
(`showk(mk(xs[0]))`), a receiver (`mk(xs[0]).total()`), a read where the
call is written (`pass(xs[0]).n + 1`, an interpolation, a condition), an
element of a literal that is given on and a returned value were not
read. Now the walk before the flow says of every call how its result is
consumed (`classify_result` in `borrow_loans.c`, by the nodes around the
call, as `classify_ident` does for a binding), and a result that is used
with no name and holds the column of a lent element when its call has
been applied is E0376 at the call (`stale_result`, in the place of
`stale_args`). What is not a use, as for a binding (6.9.9):

| the result is | then |
|---|---|
| bound by `val` or `var`, or assigned | the binding is followed as before: E0376 where it is next used |
| a statement | nothing uses it |
| what a `for` loop goes through, the subject of a `match` | the variable of the loop and the bindings of the arms are followed as before |
| read by value down to a part that can hold no pointer (`mkn(xs[0]).count`) | a plain read |
| built into a list literal or a construction | the value built is asked the same question |

One report per result: a call around a reported call (`f(Keep(g(xs[0])))`)
and a call whose argument was reported as kept in a place that outlives
it say nothing more (`Loans.stale_results`).

**A function with no binding was not read.** `loans_run` returned at once
for a function with no local and no parameter, so `show(pass(xs[0]))` on
a global list in such a function had no E0376 either, and neither had a
callee that keeps the pointer in a global (`keepg(xs[0])`). The function
is read when it lends an element of a growable list to a call
(`hands_interface_place` looks for it in the same walk).

**The inliner lost the pin and the generation of the call.** A call that
lends an element pins the list and gives the pointer the generation of
the pin (`emit_c.c`, "List element borrows"), so that a copy the callee
keeps fails its check once the call has returned ("stale pointer
dereference"). `run_function_inlining` put the body of a small callee in
the caller, where the pointer is an address of the caller with the
caller's generation: nothing pinned the list, and the copy stayed good
for as long as the caller ran. A callee that was not inlined stopped the
same program. Now a call is not inlined when an argument is the address
of a place lent for the call (inside an element of a growable list, or
behind a narrowing) and the callee can keep a pointer: its result type
can hold one, or it stores a value that can hold one outside its own
locals (`inline_loses_lent_pointer` in `lir_optimize.c`). A callee that
only reads through the pointer was never a candidate (a check of a
generation is not a pure instruction).

So the same program now stops in a default build whether or not the
callee is small, as the manual says, also when nothing changes the list:
`quiet(first(xs[0]))` ran to its end with a small `first` and stopped
with a larger one.

Tests: `tests/integration/lent_result/matrix.py` (`test_lent_result_matrix`:
6 ways the pointer comes back by 2 sizes of callee, 5 places of the list
and 8 uses, 456 programs, each accepted without a flag, E0376 in the two
checked modes and stopped under valgrind with no invalid read; 18 near
misses accepted and clean; main at 239ed1b5 had 440 of the 474 open, 16
with invalid reads), the area `lentresult` of the generated test
(`prog_fuzz_borrow_lentresult`: chains of one to three such calls),
`compile_fail/borrow/loan_element_result_*`.

Not covered here, each with its own issue: an element lent to a `?*T`
parameter is not pinned at all (#2766); an argument written after the
element that grows the list before the call starts (#2767); a result that
holds a pointer into a narrowed `var`, used where it is written, which
the default build stops and the checker accepts (#2768); the initializer
of a global, which no rule reads (#2608).

### A view of a parameter is a view of the caller's place (#2781)

Manual 2.3.1 lets a function return a view that comes from its one view,
String or list parameter, and `view_check.c` names the result of the call
by that argument (`view_origin`). For a view parameter and a growable list
that was true of the compiled code as well: the elements are not in the
value. For a String of 23 bytes or less, an array of fixed size and a
bounded vector it was not. The bytes lie in the value, the parameter was
passed by value, and `s.bytes()` in the callee was a view of the callee's
copy, dead when the function returned. A default build printed the right
text for most programs, because the bytes were still on the stack; the
issue's program, a row of `tests/conventional/accept/strings/
view_of_parameter.iron` under AddressSanitizer with
`detect_stack_use_after_return=1`, and any build that kept the copy in the
callee's frame did not.

**The convention.** Which parameter it concerns follows from the signature
alone, so a function, a method, a lambda, a method of an interface and a
function value agree with every caller, the generated dispatcher and the
function pointer casts included:

| asked of | by | answer |
|---|---|---|
| a type | `iron_type_keeps_bytes_inline` (types.c) | String, `[T; N]`, `[T; <=N]`, unless the type is lent by its kind already (`iron_type_lent_part`) |
| a function type | `iron_func_type_lends_source` | the result is a view and the parameter is of such a type |
| declared parameters | `iron_params_lend_source` (list_ownership.c) | the same, or a `var` view parameter beside it; never a `var` parameter |
| a function being lowered | `source_lent_parameter` (hir_to_lir.c) | the same on the lowered signature; never a foreign function or one the runtime implements |

A function value has no `var` parameter (`E0395`), so the first two rows
and the last two cannot disagree. A generic function is asked on the
signature of each instance, and an instance with two such parameters is
`E0369` as the declaration would be.

Such a parameter (`IronLIR_Func.param_lends_source`) is a
`const T *_iron_src_N` in C. The function copies the value on entry
(`T _vN = *_iron_src_N;`, written by `emit_func_body`), so every read of
the parameter is of that copy and nothing else about the function
changes: the holds of #2007, the copies of a `val` binding, the summaries.
The caller's place is a slot of its own (an `ALLOCA` with `source_param`,
rendered as `(*(T *)_iron_src_N)`), and `lower_expr` reads the parameter
there in two positions only (`HIR_to_LIR_Ctx.source_ctx`): inside an
expression whose type is a view, and as the argument of another such
parameter. So `s.bytes()`, `a.view()`, `a[i].bytes()`, a String lent to a
`Bytes` parameter and a parameter handed on all land in the caller's
place, and a use that is missed reads the copy, as before the change.

A caller passes the address of the place the argument is read from
(`args_by_addr`, as for a value that is lent by its kind): a local, a
field, an element, a global, its own parameter or its own `_iron_src_N`.
It passes the place also where the operand is kept for the call
(`note_operand`): the keep still holds what the place owned, and the
address is not the one of the copy, which is released after the call.
Where the argument is no place (a value built for the call, the object a
field is read out of) the address is of the variable that holds the
value: `iron_lir_compute_inline_eligible` keeps the root of such an
argument out of the values that are written where they are used
(`call.lends_source`), or the address would be of a C compound literal.
A function with such a parameter is not inlined (the inliner would have
to give the slot the caller's place), nor a candidate of `keep_move.c`,
of the pointer and length form of an array parameter, or of fusion.

The place is the one the argument names, not the one its value was read
from. The variable of a `for` loop holds the element as the round read it,
and a `var` local holds its value; either was a slot that the SSA
construction replaced by the value stored in it, which for a loop variable
is the read of the element, and the emitter wrote the address of that
element. A later operand or the callee that replaces the element then
changed what the view showed, where main printed the round's value. So a
variable at the root of such an argument (`lower_source_argument`,
`HIR_to_LIR_Ctx.source_root`) stays a variable in memory
(`alloca.source_lent`, read by `ssa_collect_addr_taken` and
`compute_escape_set`), and the address is of the variable. A `val` bound
to the read of a field or of an element gets a variable of its own in the
same way (`value_reads_place`). `tests/integration/
view_of_parameter_place.sh` runs the three loops (`rounds.iron`).

**The rule.** The callee now reads the caller's place while it runs, so a
change of that place during the call is seen by the view. The operand
rule (#1522, `borrow_operands.c`) already reports it: the callee's own
change, one made by a function value it runs, by an interface method, by
a closure that shares the local, and one made by a later operand. For an
operand given to such a parameter (`operand_lends_source`) the report is
an error of every build (`iron_borrow_violation_always`), and the operand
is held whatever its type (`hold_source`): an array of numbers owns no
memory and was not held. On main each of these programs read freed memory
in a default build (the keep was released when the call returned, the
view was used afterwards); `tests/conventional/reject/strings/
view_source_*.iron` are the ten shapes.

The error of every build is not hidden behind one that is not. A call was
looked at until its first report (`Operands.reported`); the callee read
out of a `var` global is an operand too, and "the function value may
change `g_cut`" came first and ended the look before the String was
compared. The mark now has two levels, and a call that gives an operand
to such a parameter is looked at until that operand has its error or is
clear (`settled`); where an older part of B3 already reported the same
statement, that report becomes one of every build
(`iron_borrow_violation_promote`). A function value read out of a field
(`h.cut(g)`) is a method call with no target: it is asked by the type of
the argument and of the result.

What the rule costs: a function value may run anything, so a global, or a
field or an element of one, given to a function value that returns a view
of it is rejected on every build whatever the function does (it was
rejected with the checker on before). The fix is the one the error
offers, a copy in a local. Knowing which functions a value may hold would
lift it; `prog_fuzz_borrow_viewparam` pins it as `unknown`.

Not followed: a number written to an element or to the whole of a global
array of fixed size, or to an element of a bounded vector, by the call it
is lent to. The write lists of the summaries leave out a store that frees
nothing, so the operand rule does not see it. The view then reads the
caller's array as it is after the write, which is memory that is alive,
while the parameter reads the copy made on entry (#2802).

### A view that has no one name (#2427)

The rules above name a view by one list: `view_origin()` follows a `val`,
a `var` that is bound once, a slice, a function that returns a view of its
parameter, and stops at anything else. A view with no such name was held
by nothing: a write through it changed no list (#2427), a loop over it
held none (#2733), a pointer into a list inside its element pinned none
(#2751), and a value lent out of its element was not an operand in use
(#2734). The views without one name:

| the view | what it may be |
|---|---|
| a `var` view that is assigned, or given to a `var` parameter of a callee that does not keep it | each view it was given on a path to the use |
| the value of a `match` or an `if` chain (lowered to a `var` that each arm assigns) | the view of each arm |
| a slice, `as_view()` or a `val` copy of one of these | the same, through the expression |
| a `var` copy of a view parameter | the parameter, and what it was given since |
| a `var` view parameter that the function assigns | what it was given; the caller's view on a path that does not assign it |
| the view parameter of a lambda given to a function that calls it with a view (`lambda_views`) | each view the callee gives it |

**The rule.** Nothing new is held and nothing new is a change. A site (a
statement, a call, the head of a loop, an assignment) that names such a
view is read once more for each view the name may be there, with the name
standing for that view as if a `val` were bound to it (`read_site()`,
`g_picks`); `view_origin_of()` goes on from the expression the view was
made by. What a name may be comes from one more run of the flow of the
views (`view_check.c`, `Iron_ViewLive.named`, kept per function in
`g_view_names`): the flow already carries, for every view binding, the
set of values it may hold at each point, so the readings are the ones of
the path and not of the function. A `var` view that was a view of `xs`
and is a view of `zs` by the loop is read as `zs` only.

A site that names several such views is read for every choice of theirs,
up to `SITE_READINGS` (256) readings; past that, for every choice of each
two names, which is what a rule needs: it compares one hold with one
change, and each is placed by one name. A choice in which a name is read
as an expression that names itself (a cursor, `r = r[0].subs.view()` in a
loop) names no list and is not read (`picks_circular()`); the view rule
of #2721 answers for the cursor as before.

The walks that read a site this way: the walk of the holds
(`walk_site()`), the effects of a function (`effect_site()`), the loops
of a function (`loop_for_site()`), the question of the view flow
(`view_may_change()`, and `view_holds_read()` for a view of a part of an
element of such a view), and the calls of the rule of the operands
(`check_call_site()` in `borrow_operands.c`, through
`iron_borrow_read_site()`; its `path_of()` names an element of a view by
the list the view is of). What a reading keeps for later (the hold of a
loop over the view, the holds a lambda is read under) is added to what
the readings before kept (`Structural.again`, `for_more`,
`inline_put()`). What is computed for another function, or kept for every
reading, is computed with no name read as a view (`picks_off()`).

**Giving a view variable another view changes no list.** `cur =
cur.slice(1, cur.len())` on a `var` view parameter was read as a change
of the list `cur` is a view of, and a function that advanced a view
parameter beside another view of the same list was rejected (E0377). The
target of such an assignment is the variable: `direct_change()`,
`effect_site()` and `direct_behind()` leave it out.

**What a callee writes through a view parameter (#2426).** The rule of the
operands in use listed, for a function, what it changes in the places its
callers can name: globals, `self`, `var` parameters. A view parameter
is passed by value, and a write through it (`m[0] = e`, `m[0].f = e`) was
no change of anything of the caller's: `show(gs[0].label, repl(m))`, with
`repl` writing through its `ViewMut`, read the String after it was
released, in every mode. Such a write is now in the list
(`place_write()`: a parameter of a view type, with a step under it), and
the call places it on the list the argument is a view of
(`view_argument()`: the view named as above, the argument itself where it
has no list). The generated code keeps an operand for the same reason
(`hir_to_lir.c`): a later operand that names a writable view may change
the binding the operand was read from (`operand_scan()`), and beside a
writable view a place is no more private than a global
(`operand_needs_hold_for()`). A default build of the programs of
#2426 no longer reads freed memory: a String, an interpolation and a
concatenation are kept, an element that owns a list is pinned and the
change stops the program.

**A value that is pinned, beside the view (#2426, the rest).** The first
form of that rule left out the values that are kept by a pin (a list, a
map, what a value owns: `HOLD_PIN`, `HOLD_MAP`, `HOLD_LENT`), since a pin
stops a callee that writes when it is done reading. That left
`cl(gs[0], m)`, with `cl` replacing the element through the view and
then reading the list of what it was lent, reading freed memory in a
default build, and the same for a String of such a value where the
callee replaces only the String. The manual says what happens to a value
that is not copied for a call: what it owns is kept, a String is held and
a list is pinned, and a change that would free the list stops the
program. So beside a writable view the place counts as reached whatever
the kind of keep, exactly as it does when it is read from a global, and
`prune_iter_pins` takes the pin out again where the callee changes
nothing. A callee that replaces a String of the element reads the one it
was given; one that replaces the element, or a list in it, stops at the
pin, also when the write comes after its last read (as for a global).

Two ways a view reaches the callee were not asked, and are now
(`operand_gives_view()`): a lambda written as an operand that captures a
writable view (`cl(gs[0], func() { m[0] = In(9) })`: the scan of a
closure looked for the binding itself among its captures), beside the
operand and inside a later operand. A view lives in no field, no list
and no function value bound to a name (E0369), so the operand that is a
view and the lambda that captures one are all there is.

Two more places asked the wrong question, both found by probing the
change. A view of `shared` handles is a view of elements a write
releases, and `type_needs_drop` says no for a handle (its release goes
by another route): `cl(xs[0], rp(m))` with `xs: [shared C]` was not kept
before the later operand. `type_is_freeing_view()` counts a view whose
elements are kept in any way (`hold_kind`). And a list stage over a
local list keeps nothing because "no function can name its elements"
(`list_stage_needs_loop()`): `gs.forEach(func(g: In) { m[0] = In(9) ...
})` with `m` a writable view of `gs` named them. A stage whose function
captures such a view is lowered as the loop that keeps its element, as
for a list a closure shares.

With the checker, a function value that is called with a writable view
may assign through it: `f(gs[0], gs.view_mut())` and
`show(gs[0].label, f(gs.view_mut()))` with `f` a function value were
accepted (the changes of a function value were "unknown", which reaches
globals and shared locals only). `value_call_views()` lists a write of an
element of the list the view is of for every writable view of elements
that own memory given to a function value, for the later operands
(`value_call_arguments()`) and for the call's own callee
(`check_call_own()`), as the rule of the loops does since #2738.

A slice of a view parameter (`m.slice(0, 2)`, or a `val` bound to one)
was named by nothing in this rule: `view_argument()` and the element of a
view in `path_of()` followed a view to a list and gave up at a parameter.
`show(m[0].label, repl(m.slice(0, 2)))` was accepted where
`show(m[0].label, repl(m))` is rejected, and a function that wrote through
such a slice, or gave it to a function that does, had no write in its
list, so its callers were told nothing. Such a view is now named by the
parameter (`view_parameter()`), as the parameter itself is.

`tests/integration/operand_beside_view/matrix.py` writes the kinds of
value (8) by the places (5) by the ways the view reaches the code that
writes (14) by the change (the element, the part that was lent): 1,120
programs, each checked in the three modes, built in the default mode and
run under valgrind. With the compiler from before the change 204 of them
read freed memory; now none does (24 run on and print the value the
operand held, 180 stop at the pin). 72 that ran to their end now stop: 36
where the callee writes when it is done reading (stopped for a global
before the change too, and E0377 with the checker), and 36 that lend an
object that owns a Box, which printed what the write had put there. The
checker rejects 48 more (a function value, a slice of a view parameter).
The 64 cells of a lambda bound to a `val` and called by that name with
the view are accepted by the checker and name #2775; a default build
keeps the value in them as in the others.

**The address of an element of the view.** `use(gs[0].items, m[0])` with
`var m = gs.view_mut()` and a `var` parameter, and `m[0].absorb(gs[0].items)`
with a method that changes its receiver, give the callee the address of a
place in the list the view is of. The scan of the places given by address
(#2542) compares roots, and the root of `m[0]` is the view, so the list
that was lent stayed private and unpinned: the callee that replaced it
through the address read freed memory (16 of the probes of the last
round). `place_through_view()` asks whether a place given by address to a
callee that runs code lies in an element of a writable view; the operand
beside it is then kept as beside the view itself
(`stopped_lent_beside_view_element_address`, `_receiver`).

**A lambda written in the call of a later operand.** `gs[0].label +
runs(func() { m[0] = In(7) })`, with `m` a writable view of `gs`, was
accepted: the walk of the later operands does not enter a lambda (making
one runs nothing), and the call that is given one written in place said
only that it runs something unknown, which reaches a global and a local a
closure shares. A local list is shared by no closure when the lambda
captures a view of it. The argument of a call (`show(gs[0].label,
runs(...))`) was rejected all the same, by the rule of what a call is
lent; an operator, a comparison, a compound assignment and a receiver
were not. `node_changes()` now reads the body of a lambda written as the
argument of a call the callee may run (as it does for one bound to a
`val`), when the call is read for the rule and not for the list of a
function: what it writes through a view it captures is placed on the list
the view is of.

**Not closed, each held by its issue.**

- An operand in use while a later operand, or the callee, writes through
  a view **parameter** of the function that makes the call
  (`show(xs[0].note, repl(v))` with `v` a parameter, or with the operand
  read through a second view parameter): the two are told apart or not by
  the caller, and the rule of the operands has no clash to hand it. The
  default build keeps the operand (#2734, with the values lent out of an
  element of a view parameter; the cells `operand_later` x `param_copy`,
  `lambda_param` of the matrix).
- A value lent out of an element of a view parameter (`use(v[0].items)`
  with `v` a parameter of the function or of a lambda): the rule of the
  operands holds by the name of a list, the list of a view parameter is
  the caller's, and what a caller reads of a callee (the clashes) carries
  loops, pointers and views, not the values it lends (#2734; the four
  cells `lent_*` x `param_copy`, `lambda_param` of the matrix, and 63 of
  `view_element_call`).
- A lambda bound to a `val` and called with the view, and a view
  parameter of such a lambda (#2696).
- A cursor past its first turn under a loop or a pointer: one name stands
  for one view in a reading. The view rule (#2721) rejects a view of a
  part read after the change.
- A place of more than `PLACE_MAX` steps, or a list behind a `shared`
  handle kept in a field: no place, as for a `val` view.
- After a call that always assigns its `var` view parameter the variable
  is still read as the view it was as well (the flow adds what the callee
  leaves and removes nothing): a correct program is rejected.

**Cost.** One more run of the flow of the views for a function that names
such a view, on the first one met; a function that names none pays a NULL
test at each site. `ironc check --borrow-check=on` of
`borrow_stdlib/all_modules.iron`: 610,202,351 instructions before,
610,322,823 after (callgrind). A site is read once for each choice, so a
function with many view variables that are each given many views pays for
the product: sixteen `var` views rotated in a loop and forty calls given
two of them each take seconds.

**Tests.** `tests/integration/view_no_one_name/matrix.py`
(`test_view_no_one_name_matrix`): 18 uses (a write through the view,
directly, by a callee, through an interface; a loop over it under a
change made directly, by a callee, by a function given, through an
interface; a pointer into a list inside its element; a value lent; a
later operand that writes through it) by 16 ways the view comes to be (a
`val` as the reference, the ways of the table, and two near misses that
end as a view of another list), 250 programs. Each is compared with the
same program with the list named: rejected there, it is rejected through
the view or is a listed gap; accepted, its default build runs clean under
valgrind. With the compiler before the change (`--expect-unheld`) 122
cells that are rejected now were accepted: 18 with an invalid read, 96
stopped by a run-time check, 8 that ran clean. Seven fixtures
`compile_fail/borrow/view_no_one_name_*` (E0377 in the three modes), the
near misses of `borrow_accept/view_no_one_name_near_misses.iron`, four fixtures
`compile_fail/borrow/operand_view_*` and
`operand_kept/kept_view_later_operand.iron` for #2426
(`borrow_operands_memcheck.sh`), and the
area `viewnames` of the generated test (`prog_fuzz_borrow_viewnames`):
three uses by nine ways the view has no one name by three sources, with
three near misses; of seeds 1 to 200, 124 are breaks, of which the
compiler of 2026-12-22 accepted 59. A probing round of about 2,400
programs with twins found the last two rows of the table and the two
entries on lambdas above.

### A view of something an element owns, by how it is reached (#2547)

A function that is given a list, or a view of one, may hand back a view
that is not of the list's own buffer but of something an element owns:
the text of a String (`p[0].name.bytes()`), a list in the element
(`p[0].view()`, `p[0].tags.view()`), the buffer of a StringBuilder
(`p[0].sb.bytes()`). A function or a lambda with a view parameter may
take such a view for itself and read it after a call. A change inside the
element (the field is given another value, the inner list or the builder
is added to, the element is replaced) leaves the list as it is and gives
back what the view reads. The issue was filed when the result of a call
was held as a view of the list (`VIEW_OF_LIST`), which only a change of
the list itself ends; #2695 (`VIEW_OF_PART`, `Fact.part`) and #2721 (a
part of an element of a view) closed that for the checked modes. What
main still accepted with the checker on, found by the matrix below and by
three probing passes, had eight causes:

1. **A place that goes through a view a call returned.** `val r =
   rows_of(g)` is held as a view of `g` or of something under it. A view
   taken through it (`val b = r[0].bytes()`, `r[0].tags.view()`) was
   named by the place of its source, and `place_of` names an element of
   a view as the element of what the view is a view of: `g[..]`, a
   String or a list that is not there (the element is `g[..].tags[..]`).
   A change deeper in the element (`g[0].tags[0] = name(77)`) is no
   change of `g[..]` and was accepted. This is the cause the issue
   names, one step further: the view was held as a view of an element
   of the list only. Where an element of a returned view lies is not
   known, only that it is under the argument, so the hold of a view
   whose source goes through such a view is on the argument of that
   call and on everything under it (`part_view_on_way` in
   `view_source_hold_of`, which every hold of a view is made by:
   `VIEW_OF_PART`, or `VIEW_OF_PARAM_PART` when the argument is a view
   parameter; the view nearest the root decides). The same for the
   clash of a callee that holds a view of a place under its parameter
   when the argument is such a view (`uses(rows_of(g))`, `val r =
   rows_of(g)`, `uses(r)`: `clash_under_part` in `clash_hold`), for an
   argument with no one name and a function given beside the view
   (`hold_under_view`), and for the view parameter of a lambda
   (`view_holds_of`). A change through such a view, and a loop or an
   element lent through it, keep the place `place_of` gives: a
   replacement named at a place around the real one ends what is held
   under it, and a String or a list read out of the element by value is
   a copy.
2. **A place under a view parameter, when the view given is of an array
   stored where it sits.** A view that a lambda or a callee takes of a
   part of an element of its view parameter (`val b = q[0].bytes()`) has a
   place under the parameter, which is put under what the given view is a
   view of. `view_holds_of` (a lambda bound to a `val` or written at the
   call, `lambda_views`) and `hold_under_view` (a clash of a callee:
   an argument with no one name, and a function given beside the view to
   one that calls it, `clash_given`) did that for a view of a growable
   list, of a part and of a view parameter, and dropped the hold for a
   view of an array of fixed size or of a bounded vector: `f(g.view())`
   with `g: [String; 2]` and `apply(g.view(), uses)` were compared with
   nothing. Both now go through `place_under_given`, which takes the
   array as well. The first step of such a place is the element of the
   view, which `place_of` counts as an element of a growable list
   (`stored`: it knows no more of a parameter); under an array stored
   where it sits the element is in the buffer of the list the array is
   stored in, if any, so `stored` stays what the given place has (a view
   of `gs[0].xs` with `gs` a list: what moves `gs` ends the bytes of a
   short String in it, a push to the bounded vector does not).
3. **A lambda called inside a lambda bound to a `val`, in a function
   whose callers are asked.** The body of a bound lambda is read where
   the lambda runs (`run_bound`), once for each set of holds in force
   (`bound_enter`). A lambda called inside it (`func() { chg() }()`,
   `val k = func() { chg() }` and `k()`) is first read while the outer
   one is read where it is written: code that runs later, where a clash
   is not handed to the callers (`c->later`). When the outer lambda was
   then read where it runs, the inner one was "read already under these
   holds" and skipped, so a function that was given the list (a `var`
   parameter, `self.rows` in a method) handed its callers no clash for
   it, while the same body in `main` was reported by the first reading.
   The readings are now told apart by what they do beside comparing
   (`BoundWalk.asks`: hand clashes to the callers, ask no caller,
   neither), so the inner lambda is read again where it runs.
4. **A view parameter that a lambda hands to a second lambda.** `val k
   = func(q2: View[T]) { f(q2) }` gives `f` its own parameter. The view
   parameter of a lambda is read as each view it is given
   (`lambda_views`), and what `f` is given here is the parameter `q2`: a
   view `f` takes of a part of an element (`q[0].bytes()`) was placed
   under `q2`, a name no function changes, and not under what `k` is
   given where it is called (`k(g.view())`). A hold whose root is such a
   parameter is now placed under each view the parameter is given, and
   so on through the lambdas that hand it on (`holds_under_given`, eight
   through however many there are: a lambda bound to a `val` cannot call
   itself, and a parameter met twice on the way is left as it is; the
   hold under the parameter of the calling lambda stays beside them).
   The parameter itself, read as each view it is given
   (`view_holds_of` for the parameter as the origin: a function with a
   name that is given `q2`, `uses(q2)`, `part(q2)`), is resolved the
   same way.
5. **A view a lambda takes itself, in a function whose callers are
   asked.** The second walk (`view_round`) holds the views the flow says
   are read after a call. A lambda bound to a `val` that is called with
   nothing held (`val k = func() { val b = self.tag.bytes()  chg()
   read(b) }`, `k()`) was read where it runs by the first walk, which
   knows no view; the second walk met "read already with nothing held"
   and skipped it, so the view the lambda takes was held only in the
   reading where the lambda is written: code that runs later, which
   hands the callers no clash. In `main`, over a global, that reading
   reports; in a method, for a view of a part of `self`, nobody did. The
   second walk now makes that reading too (`BoundWalk.asks`, bit 4). It
   holds the views the lambda takes itself and no other
   (`Structural.own_views`, `views_live_at`): the flow read the body
   where it is written, so a view of the function that is read after the
   lambda is written is live at every call in the body for the flow, but
   is not read after the lambda ran unless the call that runs it holds
   it, and then the reading is one with holds, as before. (Without that
   filter `relay_two` of `borrow_accept/for_callee_chain_near_misses`
   was rejected.)
6. **A view of `self` in a lambda that runs later.** A lambda that is
   returned, bound to a `var`, kept in a list or given to a function
   value is read where it is written (`c->later`), and a hold and a
   change of such code are a clash for the callers only under roots the
   closure has as the function had them (`later_root`: a global, a
   handle parameter). `self` was left out as "a copy in the closure".
   It is not: a closure reaches the object the method runs on
   (`gb.mk()` returns a lambda that prints `self.tag`; after `gb.tag =
   ...` it prints the new text), so `val b = self.tag.bytes()`,
   `chg()`, a read of `b` in such a lambda read freed memory when the
   method ran on the global `chg` changes. `self` is now such a root,
   and the call of the method that gives the global is the error ("in a
   closure that it returns or keeps").
7. **A view of an array of fixed size given to a function value of an
   origin the code does not show.** A view of an array stored where it
   sits is ended by no change of the array (`unknown_reaches`), so
   giving one to a function value (`var k = uses`, `ks[0](g.view())`,
   the function parameter of a lambda) was accepted, while a view of a
   list was not ("cannot run a function value, which may change `g`").
   But the function behind the value may be one that takes a view of
   something an element owns and runs a change of the element, the
   callee of this issue. A view that is given to such a value now
   stands for the parts of its elements too (`unknown_given`:
   `hold_part` on the hold before `unknown_held`). An array whose
   elements own nothing (`[Int; 2]`) is given as before.
8. **A view that is the result of a call on one path only.** `var r =
   ss.view()`, `if c { r = tags_of(g) }`, or a view chosen by a `match`,
   has no one name: a view taken through it (`r[0].bytes()`) is held
   under each view the flow says `r` may be (`view_holds_named`,
   `view_holds_read`, #2427 and #2721). Cause 1 was closed where the
   view has one name (`part_view_on_way`) and not there. An element of a
   view that is a view of a part had no place and was dropped
   (`element_places`), so nothing was held for the result of the call;
   it now has the hold of that view, on the place and on everything
   under it (`Structural.element_parts`, `named_parts`). And where the
   result came from a call that was given a view parameter, the flow
   names the value by the parameter with the mark of a part
   (`Fact.part`), which `Iron_ViewLive.named` and `.element` did not
   hand on: `r` was read as the parameter itself, and the bytes were
   held at an element of what the caller gave. Both callbacks now say
   `part`; a name read as such a value is followed as the result of a
   call is (`ViewPick.part`, `view_origin_of`), and an element of it is
   an element of a view of a part (`Structural.part_elements`).

`test_view_part_matrix` (`tests/integration/view_part_matrix.py`) holds
the shapes. One step: what the element owns (5) by where the list lies
(a list, an array of fixed size, a bounded vector, a field of a global,
`self.rows`, a `var` parameter) by how the view of the part is reached
(16: returned by a function of the list or of a view of it, by a lambda,
a method, an interface method, a function value, through a slice; taken
by a callee or a lambda of its view parameter, by a function given
beside the view, by a lambda that a second lambda hands its view
parameter to, or by a lambda that names the array itself; looped over;
given on). Two steps (causes 1 and 8): what an
element of the returned view owns (3) by the same six places by how the
second view is taken through the first (10: by the holder, by a callee or
a lambda that is given the returned view, by a function given beside it,
by a second function, through a view of the list; and through a view
that is the result on one path only: a `var` view that is assigned, a
view chosen by a `match`, the same `var` in a function with a view
parameter). Each by how the
change is made (a named function, a method, a lambda in place, a stored
function value, an interface method) by what is changed, as a break and
as a near miss (the same change under another list of the type): 13,440
programs. Main at e7c1f442 accepted 994 of the 6,000 breaks of the
first 12,000 (600 of cause 1, 144 of cause 2, 34 of cause 3, 216 of
cause 4), and main at 1ebc0099 504 of the 720 breaks of the three routes
of cause 8; every break is
now `E0377` in the three modes, and every near miss is accepted but
where a function value of an origin the code does not show is called
(`stored`, `fnparam`: #2376), and where a lambda bound to a `val` names
a growable list or a `var` parameter (`E0328`, `E0271`: no view
question). The ctest checks 3,312 of the cells and builds 394 of them
without the rule: a break reads freed memory under valgrind, a near miss
runs clean. `--full` checks the whole product. Causes 5 to 7 have no
cell (the containers of the matrix are lists, and a lambda may not
capture `self` when it owns one): they are held by fixtures, found by
probing (2,744 more programs around lambdas, of which the checker with
causes 1 to 5 accepted 112 that read freed memory: 96 of them closed by
the unbounded resolution of cause 4 and by causes 6 and 7, 16 are
#2898; then 1,252 programs of a third pass, which found the 14 of
cause 8 and the 10 of #2906). Fixtures:
`compile_fail/borrow/view_read_by_part_*` (23) and
`borrow_accept/view_part_near_misses` (a bounded vector added to under a
view of a part, a view read before the change and taken again after it,
a lambda called in a lambda with the change under another list, a lambda
that hands its view parameter on, a lambda of a method that takes a view
of a part of `self` while another object is changed, or after the change,
a view of the method read before a lambda it wrote runs, a lambda the
method returns or hands to a second lambda that changes another object,
a function value given a view of an array of numbers, and a view with
two origins or out of a `match` with the change under another list).

Still accepted with the checker on: a view given as an argument, read
after a callee pointed the shared handle it was taken through elsewhere
(#2674), and the result of a lambda that returns a view of a part of its
view parameter, when the lambda is called in a second lambda with that
one's view parameter (#2898: the flow of the view check gives the result
the values of the argument without the mark of a part), and a write
through a writable view that a function returned, one field into an
element (`m[0].label = ...` with `m` out of `kids_mut(g)`, #2906: the
change is named at an element of `g`, one level above where it is).

A default build accepts every one of these, as it accepts every program
that only the hold of a view rejects: #2840.

### Globals of a library in its consumers (#1612)

A stub declares the `pub` globals of its library, so a consumer names
them: it can loop over one, lend a place under one, or read one in a task,
while a function of the library changes it. Before, no rule had to follow
a library's global into a consumer, since no consumer could name one. The
summary of a stub function resolves `globals(w: g)` to the stub's
declaration of `g` (`program_global`), and three rules read it:

- **Operands in use.** `global(g) PATH` of an `//iron:changes` line names
  the stub's declaration (`stub_global`), and the item is compared place by
  place, as for a global of the program. `stub_changes_fuzz_globals` holds
  the stub build to the source build's verdict here.
- **B3.** A stub function has no body to read effects from, and its
  summary's `restructures` speaks of parameters only. Each global of a stub
  that its summary lists as written becomes an effect that replaces the
  global (`library_global_effects` in `borrow_structural.c`), and
  `globals(w)`, which names none, one for every global the function's stub
  declares. A global that is a number, a flag or a text gets none: no hold
  is under it. `globals(w: g)` is complete (the thread rule relies on it), so
  no restructuring is missed; it also counts element and field writes, so a
  function that only assigns `g[0].v` is rejected in a loop over `g` where
  the source build accepts it. That over-rejection is pinned in
  `tests/integration/stub_globals.sh` (`loop_element`); closing it needs
  the stub to say what a function does to each global it writes. The mark
  "may assign the global as a whole", which a stub does not carry, is set
  for a written global the stub declares (`read_named_globals`), so an
  interface variable of a library replaced by a library function during
  one of its methods is reported.
- **B7.** What is written is read from bodies (`build_written`), and a
  stub has none: a `var` global a stub declares counts as written
  (`library_var`), since the library may write it in a function with no
  summary, and so does a `val` whose type is not inert (`type_inert`: it
  holds a handle, a pointer, a closure or an interface value), since the
  library writes the object behind it. The key of the result cache covers them
  (`iron_borrow_global_writes_hash`).

A private global of a library still has no declaration in a consumer, and
counts as written wherever a stub names it (#1721). A name in a stub's
`globals(...)` is looked up in that stub first. When only the stub of
another library declares it, the name is that library's `pub` global or a
private one of this library, and the stub does not say which: the summary
lists it both ways, with the declaration and with none
(`read_named_globals`, pinned as `other_private_read` in
`tests/integration/stub_globals.sh`). Each name of a destructuring
`pub val (a, b) = e` is declared in the stub by itself, as the summaries
name it (#1722).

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

The rules see a separate block for each expanded `comptime for` field.
Forward flow leaves that block and runs its defers before entering the next
one. Each selected compile-time conditional arm is a block as well. These
scope exits also apply during cleanup.

The table includes missed diagnostics and rejections of correct programs.

| Rule | Not followed |
|---|---|
| Forward flow (B1, B2, B7 and the always-on view check) | A condition read from a binding or returned by a call can lead to either branch. Forward flow resolves Boolean literals, negation and `and` or `or` when the operands determine the result. |
| Heap ownership before B2 | After freeing a heap binding, assigning it a new allocation in each of two exhaustive match arms can still raise E0207 on the second arm. The separate heap checker in `escape.c` tracks releases in lexical order. It would need the release state at each branch entry and a join over its exits. Its W0607 warning also counts a `free` in an unreachable conditional. |
| Linking a checked stub consumer | The `shapes` library in `borrow_stub.sh` and a packed consumer that only calls `stronger` both emit `Iron_slot_init`. Strict checking succeeds, then linking the consumer with `libshapes.a` reports a duplicate definition. Constructor emission for public stub types needs to agree with the library archive on which side supplies the definition. |
| B1 | later uses of callback arguments beyond the first 64 slots; a restore to a save point of unknown age; a pointer stored in a `Mutex` or `RWLock` through a guard that is not a `val`, a directly tracked guard variable, a guard parameter (what the body stores through it is summarized as `p>g`), or the `lock()` call itself (`lent_from`) (a guard is held only by a local, a parameter or a temporary since E0386); a value with a `drop` of its own held in a `Mutex` or `RWLock`, whose type is not part of the lock's type; pointers into `shared` objects whose last handle cannot be identified (direct local handles are tracked in `borrow_rc.c`, handles in places of a confined local aggregate as holders, and one handle field in `rc_candidate`); a pointer to a list element that a function without a body leaves in storage of its caller, unless its declared summary says `stale(a)`; what a closure does when it runs, unless it is written at the call or held by a `val` or by a `var` that is never assigned and only called (`held_lambda`; and then only arena resets and restores, and the assignment of an interface variable), an element of a local list that has places (see "Places of a local aggregate") read at a constant index and called, when the value stored there is written as a lambda (`list_element_lambda`, the same effects), a known callback installed on a local keeper and invoked by a forwarding method or called through its field (`h.cb()`); unknown keepers, a closure read from a parameter, and an element at a computed index or of a list that has no places are not followed; a `shared` handle that a callee releases by assigning the `var` parameter it was given, unless the callee's whole body is that one assignment of a new `shared` allocation that does not read the parameter (`releases(a)`): a conditional assignment or a callee that may keep the old handle is not followed; a pointer into a `shared` object held by a row that stands for several pointers, a list or an object with more than one pointer field (`forget_aggregate_rc`), except a local list that starts empty, gets one append as a statement of the function body and is otherwise only passed to a function that reads every element (`rc_list_use`) or whose length is taken, and an element of a confined local list (places); a call-scoped pointer into a narrowed variable stored by a call (an unknown setter, an alias, a `var` parameter, a keeper or a map), read after the variable is given another value: a pointer to the whole payload is then stale at run time while a pointer to one of its fields is not, and B1 does not tell them apart (`narrow_setter` in the generated test); a captured `var` whose cell an unknown holder keeps past its block (a cell no closure keeps past the function ends with its block, and one whose closure is a part of a local list or object that is only called ends with that local's block: `find_dying_cells`, `aggregate_scope`, `ls_scope_exit`); a `drop` value reached through a `shared` handle, a pointer or a generic container (`type_has_drop` follows fields, tuples and lists held by value), except an entry of a confined local `Map[Int, V]`; a pointer into the value of an interface place that another function made: the result of a getter of a concrete object or of a function that returns into a global, a pointer one method keeps in a field of `self`, an interface value inside the value, an element a callee assigns through a view parameter, a place in a `shared` object whose type holds an interface value when its last handle goes (#2278; see "A pointer into the value of an interface place") |
| B1, the other way | a store by a call is added to what the destination held unless the callee replaces the whole value (`replaces(a>b)`) or directly assigns a known field of the local. A setter that assigns on one path only, that does something after the assignment, that reads the field first, or that is called through a pointer alias, a `shared` handle or a part of a local, leaves the destination borrowing from what it was given before: a "may be used after" report on a program that replaced the pointer in time. `loan_setter_replaced_on_one_path` and `loan_setter_other_field_kept` pin the two commonest shapes; in both the report is right for the program as written. Removing an entry from a list or a map (`pop`, `remove`, `clear`) does not end the loans of what it held either (`store_adds` in the generated test) |
| Empty list warning | Fields, parameters, globals and locals passed by name, addressed or captured can be changed through another name. Reassignment and potentially growing methods discard the fact. A length that may guard access also discards it. A length used only for printing or for the index of the same list preserves the fact. |
| B2 | E0325 handles repeated awaits on every build. A user-defined method can reorder a list parameter between awaits, even if the method is named `len` or `is_empty`. B2 does not follow a handle in an element whose index is anything but proven integer function calls or `+`, `-`, `*`, `/`, `%` of integer literals, local bindings and fields of local values that no closure mentions and whose address is not taken (`index_known` in `borrow_consume.c`), or a handle a callee ends without proving the end on every path compatible with a known argument or with a later test of the immutable binding given for its entry test, in a place its summary names (`borrow_takes.c`: a parameter, fields of it, and at most one element at a literal or value-parameter index, not used again after the take and not mentioned by a closure or handed on); a lambda kept by a function value or by a callee without a body or a declared summary |
| B3 | **rejected and right to run:** a change of one element of a list, or of a list inside it, under a loop over a list inside another element of the same list (`for s in xss[0] { xss[1].clear() }`): an element is named without its index (#1764; `for_iface_list_pin_ok`); a value whose type has a `drop` or `copy` block that changes a list, mentioned whole inside a loop over that list in a way that in fact runs neither block (moved into a result, returned, the receiver of a built-in method that copies nothing such as `cs.len()`): the blocks are placed by type, not by flow (`iron_borrow_blocks_at`); a value of an interface, function or generic type stands for every block of the program; a function value read out of storage that is given a function which changes a global, or given another function value read out of storage: the function behind it may hold a view of the global while it runs what it is given (#2570, a "may" rule kept by the decision on #2648). Two programs that run clean are rejected by it: `lab(xs[0])` in `tests/conventional/accept/generated/closures_func.iron` (listed in `known.txt`), and a chain of handlers `middleware[i](note)` whose `note` adds to a global log. The rewrites that are accepted: an interface in place of the function value (`var middleware: [Handler]`, `middleware[i].handle(note)`, whose implementations are read), the state given as an argument (`middleware[i](note, log)` with `note(out: Log)`), or the function given by name or as a lambda that runs no stored function value (`lab(twice)`); **accepted and wrong:** a second name of an object that is not a followed copy: a local `val` copy of a global `var` handle when a statement after it in its block may assign the global, awaits a task, or mentions the copy in a lambda, a task or a `defer`, or when the function runs a function it is given (`for_global_copy_assigned_later`, `for_global_copy_named_in_lambda`, `for_global_copy_function_parameter`); a global `val` that copies a global `var`; a handle read out of a field of a global or of any other storage (`val k = holder.h`, then a loop over `k.list` and a change of `holder.h.list`: #1731 is the same question for the thread rule and is the owner's; `for_handle_from_global_field`); all four in `elide_parity_known.txt`, the generated test counts them as `global_handle_copy` (#1769); a function of a library stub that runs the function it is given inside a loop over a global of the library, when the function given changes that global through another function of the library: the stub has no body to read the loop from (#1760); a function of a library stub that loops over a list of its `var` parameter or behind a handle it is given and changes the same list through a global of the library, called by a consumer with that global: the stub does not state what the function holds while it makes a change (#1770); a list a method changes when it is called through an interface (`gpoke.poke()` with `Wiper.poke` popping a global list) while a loop or a lent element holds the list: B3 reads what a body changes, and the signature has no body; its summary's `globals(w: g)` also counts element and field writes, so reading it would reject a method that only assigns `g[0].v` (`iface_effects` in the generated test); a `shared` list in a field iterated by a `for` loop and added to or removed from in its body: the field may be given another list (`start_for`; `rc_list_field` in the generated test; its elements are held since #2135); callback invocation through an unknown function value, including during a `nocopy` loan; an element replaced, or a list stored in it changed, under a loop over the list (#1538, #2135) by a function value read out of storage when the list is behind `self`, a `var` parameter, a pointer or a handle (a global and a local that a closure shares are followed), a bounded vector or an array of fixed size behind those as well, also under a loop over a view of it, whose round keeps nothing of a builder in the element (#2539; an interface value is kept since #2759): where a change of the list stops at the pin at run time, this reads freed memory (`tests/integration/borrow_for_element_gaps/`, #2287); an interface variable replaced during one of its methods by anything but an assignment written in a closure that the method runs, or a call in that closure of a function that may assign the global as a whole (an inferred mark on its `globals(w: g)` entry, kept through callers; a declared summary or a library stub does not carry it): see the gap table; lists reached through an unresolved pointer field or through a function value whose body is not known; a list iterated while a closure runs by a method the callee hands both on to (`iron_borrow_param_iterated_during` follows functions), or through a path longer than one field of the receiver; a function value that one call keeps and a later call runs (`keep(clear_names)`, then `fire()` in a loop over the list `clear_names` replaces): a function given to the call that runs it is followed (#1723), and so is a local `val` bound to a named function, a lambda or a parameter (#1763); one read out of a `var`, a global, a field or an element, the result of a call, and a parameter of a lambda bound to a `val` is not, since what it changes is not known where it is run, with the library's source or through its stub (#1740, #1763; `for_kept_function_run_later`, `for_function_from_list_element`, `for_function_from_call_result`, in `elide_parity_known.txt`) |
| B3, operands in use | **accepted and wrong:** a callee that lends by value a place behind `self`, a `var` parameter, a pointer or a handle to a call that runs a function value the callee did not receive as a parameter (one kept in a field of the object, an element, a `var`, the result of a call) and then uses what it was lent, when the function value reaches that place (`total()` doing `after(self.items, self.hook)` with the hook a closure that replaces `items` of the same object). No fact about the callee helps there: either every call that lends such a place while an unseen function value runs is rejected, which rejects methods of the standard library (`MlDataLoader.next`, `MlDataset.get_batch`), or the gap stays; it waits for the owner's answer on #1522. The same holds for a closure kept in a field behind a handle or `self` that replaces the field while it runs (#1542), and for a function parameter that the callee runs after it went through a `var`, a list, a field, a function's result or the parameter of a lambda kept in a `val` (`parameter_*`). All are pinned in `tests/integration/borrow_operand_gaps/` (accepted; the keep-alive of the generated code makes them memory-safe in every mode). When the function value is the callee's own parameter the caller is told (`lends`, #1534) and the call that knows the function is rejected. A lent global and a lent local that a closure or a pointer shares are rejected. **Rejected and correct:** as a later operand, a call of a function value is taken to change everything it could reach (globals, locals a closure or a pointer shares, places behind `self`, a `var` parameter, a pointer or a handle), so a call that runs a harmless one while such a place is in use is rejected; a place reached through a pointer kept in a binding is compared by type, not by what the pointer was taken from, which rejects more than needed. Through a library stub (#1635): a function whose list the stub writes as `all` (a type the stub cannot name, more than 64 places), every function of a stub older than format 7, and a function that calls a method of a library interface which a type of the program implements with a change of its receiver or of a `var` parameter, count as changing everything, where the same program with the library's source is compared place by place. A program built with the checker off is not checked at all: the same calls read freed memory there (#1522) |
| The always-on view check (E0370) | a global list or String changed by a function the code calls by name, or by a chain of them, while a view of it is live: the check follows direct changes, `var` arguments and lambdas at the call only. A function's summary says `globals(w: g)` as a "may" fact, and E0370 is on every build: reporting it would reject correct programs that compile today. Where the checker is on, B3 holds the view until it is last read and reports the call as E0377 (#2228, "A view is held until it is last read"); a default build accepts it and nothing stops the program at run time. A change made through an interface method, a function value read out of storage or a function given beside the view is followed since #2376 ("A view against an interface, a stored function value and a function given beside it"). A function value whose function holds the view while it runs a function it is given is followed since #2570 ("A function given to a function value"). Not followed with the checker either: a callee without a body, a `shared` handle a callee reads out of a field of what it was given (`tests/integration/borrow_view_read_gaps/`) |
| B4 | field-specific results of opaque multi-field constructors and callees; individual origins in a list with mixed elements or unknown mutations; a lambda that stores its own parameter in a global, unless it is held by a `val`, or by a `var` that is never assigned, and called by that name, or the callee proves the direct short-lived argument described below |
| B7 | a second holder of a strong handle reached through storage or with uncertain identity; a global written through a pointer to it that was stored first (a write is recorded for a method on the global whose summary says `restructures(self)`, `x>self` or `writes(self)`, and for `f(global)` with `writes(a)`); a read through a callee whose summary says `globals(r)` without names (only a declaration in the program can say so: the standard library names its globals, and a stub repeats what the library declared); a write through a handle read out of a global, by a function given it or through a copy of it (`touch(g)`, `val c = g; c.v = 1`): it is a write of nothing the rule follows, so a task and another thread that both do it are accepted (#1731; `1731_global_handle_argument` in `thread_fuzz.py`); state a C library shares between its callers without a lock and without a main-thread rule (raylib's random generator: a lone task that uses it is correct, so only `main-thread` functions are reported); a function value a task calls whose function the task cannot see: a parameter of the function around the task, an element of a list of functions or a `var` declared before it, the result of a call whose callee names no function (a function the task names, and a `val` around it bound to a named function or a lambda, are followed, #1763): the globals it touches are not the task's, so a race through it is accepted; stores to undeclared fields and conversions to undeclared interfaces carry no thread-safety promise |
| reach | a type of a library stub of format 1: nothing states what its blocks reach, so strict reports any value that holds it (`collect_stub_blocks` in `borrow_reach.c`). In formats 2 through 6 the stamp of `drop` and `copy` is the join over the library's types the object holds in fields (`type_blocks` in `borrow_stub.c`), which over-counts. Inserted calls of types whose source is in the build are followed by type, which over-counts |

## What closing the remaining gaps would take

B2 now checks resources of a C library ended by a call. Raylib declares
its resource types `nocopy` and marks unloading or transferring an owner
with `consumes(a)`. Using that place again before reassignment is E0375.

Each row of the table above that is still open, with what the checker
would have to know, where that knowledge could come from, the risk of
rejecting a correct program, and a rough size. "Annotation" means a new
`//iron:` hint or summary item; none of these needs lifetime syntax.

| Gap | What must be known | Where it could come from | Risk of a false rejection | Size |
|---|---|---|---|---|
| A closure read from a parameter, from a field of anything but a local whose every use is known, or from a list at a computed index or that has no places, and called (B1) | which lambda the function value is | nothing local: the value may be any closure of its type. A whole-program pass could list the lambdas that reach a field, but one unknown writer makes the set open. A local holder or list whose writers are all in the function is followed (closed table) | high unless every writer of the place is seen; an interface instead of a function value gives the checker the implementors | large, and it changes the "one function at a time, callee summaries only" structure (I4) |
| A `shared` object with more than one handle (B1, B7) | that the last handle is gone, or that a task and its starter reach the same object | Direct local copies and assignments update a set of holders for each allocation. B1 ends the loan when assignment or scope exit removes the last holder. B7 records the object at spawn and compares it with the object used before the matching await. A handle stored in an element or a field of a confined local aggregate that is only gone through is a holder too (B1). Any other store, a stored closure or a call that may keep the handle loses the proof. An incoming parameter supplies identity for B7 only. | a handle that holds different objects on two joined paths hides its later release (a release under a condition itself is followed, as a "may" fact qualified by the path's conditions); separate executions of an allocation site can leave older objects alive | proving uniqueness for parameters would require a caller guarantee |
| A captured cell whose closure is kept in aggregate storage that is used other than by calling its parts, or passed to a function that keeps it (B1) | the last holder’s scope | alias and escape information about the aggregate and its copies | open for unknown holders | depends on storage tracking |
| A pointer into a `shared` object kept in a list, read after the last handle is gone (B1), when the list is not a confined local (it is passed, assigned, iterated, indexed by a value, or appended to in a loop or a branch) or the stored pointer may point into more than one object. A confined local list keeps a row per element (places, `shared_list_places`); an object with several pointer fields keeps one per field (`shared_two_fields`) | which element holds which object | a points-to fact per element that survives the list being passed or changed by code B1 does not see | rejecting correct code that replaces or never reads the stale element | large: per-element facts through calls |
| A `drop` value reached through a `shared` handle or a pointer (B1) | when the object is destroyed | the same knowledge as "every handle is gone", above | – | follows from the `shared` row |
| A `drop` value in a generic container (B1), other than an entry of a confined local `Map[Int, V]` (places: written only by `put`, `remove` and `clear` with literal keys or one key binding, `map_drop_entries`) | which live entry owns the loan when its destructor runs | entries of a map that is also read (`get`), iterated, passed, or keyed by values the checker cannot name; other generic containers | demonstrated false rejection when `type_has_drop` follows type arguments and scope exit tests the enclosing binding (`map_drop_sibling`) | needs which entry a key names when keys are values |
| A handle ended on a path the caller cannot select, or at an index outside the integer proof (B2) | which path was taken and which element was moved | the literal Bool argument of an entry test selects the callee's path, and so does a later test of the local `val` or value parameter given as that argument. An index helper can return early on a comparison of repeatable integers. Other control flow, global reads, multiple element projections and computed indices inside take summaries remain open | a "may" take confuses the caller's live element with the moved one | a returned Bool would need to qualify the take at uses of that result |
| A lambda kept by a function value, or by a function without a body and without a summary (B2) | what the unknown callee does with it | only a declaration, which a program cannot write for its own extern functions (#1132): the standard library declares its runtime functions, and the `//iron:noborrow` function that calls an extern answers for it. A function value's type would have to carry a summary, which is lifetime syntax by another name | – | no change proposed; `--report-borrow=json` now lists the bodiless functions that are taken on trust (`"summary": "assumed"`) |
| An interface variable replaced during one of its methods, other than by a closure the method runs (B3) | that the method, or something it calls, assigns the variable *on the path the call takes* | the summary facts are "may" facts. `Small.act(change: Bool)` with `if change { active = Small(3) }` is summarized `writes(self), globals(w: active)`: `active.act(true)` panics at run time ("an interface value was replaced while one of its methods is running"), `active.act(false)` is correct, and comparing `globals(w: g)` with the receiver of the running call rejects both. `writes(self)` is set by any method that assigns a field of its own object, so comparing it with the receiver would reject every setter called on an interface variable. A sound report needs a "must" fact: the method assigns `g` on every path, inferred per body through its callees and intersected, not joined, over the implementations at the interface signature | high with the present summary facts; none with a "must" item | measured (2026-12): the "must" item under the call's literal `Bool` arguments, met over the implementations, came to about 210 lines in `borrow_summary.c`, `borrow_infer.c` and `borrow_structural.c`, for method calls on global interface variables that appear only in fixtures (10 calls in 4 files); not carried. Known-gap traps: `interface_replaced_by_own_method`, `interface_replaced_by_own_method_callee` |
| Lists reached through a pointer field of a `var` holder, an opaque constructor, or an unknown function value (B3) | which list the current pointer denotes | precise field origins at each mutation and a resolved callee; a `var` field of a `val` holder is followed (closed table) | joining possible field origins can confuse sibling lists | alias-sensitive analysis |
| A second holder of a `shared` handle that is a field, an element or an argument (B7) | that two expressions are the same handle | direct local aliases and immediate extraction from a known aggregate are covered below; other loads and arguments need the stored object to be identified | medium | requires tracking the storage itself |
| A global written through a pointer to it that was stored first (B7) | which global the stored pointer points to after a conditional store, offset or call | a points-to fact per stored pointer; B4 already forbids storing a pointer to a *local* in a long-lived place, so the pointer can only be to another global or to heap storage. A summary item "`a` may point to the global `g`" would be needed for each place it is stored in | medium: any imprecision here reports a race that is not one | large |
| Undeclared fields and interfaces crossing tasks (B7) | the concrete object or closure | `task-field(O.f)` and `task-interface(I)` describe all instances, including those never shared. The report shows these facts. A written `threadsafe` checks every store or implementation. Arguments and type parameters are checked per call through `task(a)` and `task(T)`. | Manual 5.3.1 and 6.9.8 | – |
| Strict mode with a format 1 stub, or a joined `drop` or `copy` stamp in formats 2 through 6 | which inserted block the consumer runs | rebuilding a format 1 library supplies its missing block stamps. The current writer still joins the public object's own block with blocks of private types reached through its fields, separately for `drop` and `copy` (`type_blocks`). A consumer cannot recover those private declarations from the stub | an extra reachability edge can make a correct function fail strict checking | distinguishing the private blocks requires new information from the writer and matching those blocks to operations in the consumer |
| Foreign code (C, `//iron:noborrow` bodies, the standard library's declared summaries) | what the code does | outside the language. `--report-borrow=json` names every bodiless function the package reaches and marks those whose default summary is an assumption | – | – |

**Decisions of 2026-12-11 (#1110).** Every row above was looked at again
with a probe program. None is closed by a change that is sound and of use;
the reasons, row by row:

- *A closure read from a field, a parameter or a list.* Narrowed: a
  closure in a field of a local whose every writer is in the function, and
  an element at a constant index of a local list that has places (see
  "Places of a local aggregate"), are followed (closed table). The rest stays open. The set of
  lambdas that reach a parameter, a field of anything else or an element
  at a computed index is open as soon as one writer is not seen, and a
  pass over the whole program gives up "one function at a time". A
  computed index into a closed list would be a "may" over the elements,
  which rejects a correct program that never calls the element that
  resets.
- *A `shared` object with more than one handle.* A release under a
  condition and a release by a closure written at a call are closed (see
  the table below). What remains has two causes. A handle that may hold
  one of two objects gives no loan at all: a pointer taken through it
  borrows from a column only when the handle holds one known object
  (`iron_rc_identity`), and a join keeps the loans every path has. Loans
  that only some paths have, on these columns, are what lets a release on
  one path invent a use on another, so this needs the path conditions
  carried on loans as well as on releases. Handles in a field, an element
  or a kept closure need the storage itself to be followed.
  *Update (2026-12-11, places):* a handle in an element or a field of a
  confined local aggregate that is only gone through is a holder. A handle
  that may hold one of two objects, and handles in a kept closure, stay
  open.
- *A captured cell whose closure is kept in aggregate storage.* Narrowed.
  A closure passed to a function that only calls it is followed
  (`cell_closure_passed`). One kept in a local list or object is a real
  trap (the cell is freed with the aggregate). When the local has places
  (see "Places of a local aggregate") and every use of its parts is a call,
  the closure is stored in one part and nothing else can hold it, so the
  cell ends with the local's block (closed table). An aggregate that is
  copied, passed, iterated, read inside a closure, or whose part is read
  out as a value, may give the closure to another holder: that stays open,
  as does a list grown under a condition or in a loop (the list must be grown in its own block: `ptr_cell_kept_in_list_pushed_in_if`), an object built by
  an `init`, and a field assigned after construction.
- *A pointer into a `shared` object kept in a list.* Stays open: a row
  stands for every element, and keeping the object's loans on it rejects
  `sibling_element` of `rc_local_handles.iron`, which reads the live
  element.
  *Update (2026-12-11, places):* closed for a confined local list, where
  each element has a row (see "Places of a local aggregate");
  `sibling_element` stays accepted.
- *A `drop` value reached through a `shared` handle or a pointer.* Follows
  the `shared` row.
- *A `drop` value in a generic container.* Stays open: the direct change
  rejects `map_drop_sibling.iron`.
  *Update (2026-12-11, places):* closed for an entry of a confined local
  `Map[Int, V]`; `map_drop_sibling.iron` stays accepted (its map is a
  field, not a confined local).
- *A handle a callee ends on some paths only.* An entry `if` on a Bool value
  parameter gives two sets of places. Each set is intersected over exits
  after defers and possible refills. A literal argument selects a set.
  A nonliteral argument uses only the common takes at the call. When it is
  a local `val` or a value parameter, the caller also keeps the other takes
  qualified by it (`COND` in `borrow_consume.c`), as a fact that holds on
  every path to a point; an `if` that tests the binding (or its `not`)
  turns them into ends on the branch where the binding has the needed value
  and drops them on the other. Declaring the binding again drops them too,
  and so do the refills that drop any other end. A handle that two calls
  end under different conditions keeps none. A conditional take
  also stays out of a Bool-returning helper's summary. In a trial,
  `if finish(jobs, run) { await jobs[0] }` was caught, but
  `if finish(jobs, run) { if not run { await jobs[0] } }` was rejected
  too. The inner await is unreachable because the helper returns its
  entry test. `task_take_bool_argument` covers this and a literal caller.
  The caller keeps a conditional take only where the handle definitely
  ended on all incoming paths. Directly returning
  `jobs[i]` or `h.job` of type `Task[Int]` gives E0286 because it would
  copy a nocopy value. Returning either with `.take()` moves the caller's
  place at the call, even if the returned handle is awaited later.
- *A lambda kept by a function value or a bodiless function.* No change
  proposed, as before.
- *An interface variable replaced by the method itself.* Not done. The
  "must" fact is sound, but it only reports a call that panics every time
  it is reached. Written out (2026-12) as a must-assign walk of each body
  under each literal `Bool` argument (an `if` on the parameter or a
  literal takes its branch; loops, `match` and early returns fail
  closed; a callee counts when it assigns the global whatever it is
  given), met over the implementations at the signature, it came to about
  210 lines of analyzer code. Method calls on global interface variables
  appear only in fixtures (10 calls in 4 files), so it was not carried.
  The two traps are kept as known gaps (`interface_replaced_by_own_method`,
  `interface_replaced_by_own_method_callee`: accepted, panic at run time).
  An argument that is not a literal, and a method that decides by a
  condition of its own (`if self.done { active = Next() }`), stay open
  even with it: only a "may" fact covers them, and a "may" fact rejects
  correct programs whose runs never take the assigning path while the
  method runs on that variable (`active.act(false)`).
- *Lists reached through a mutable pointer field, an opaque constructor or
  a function value.* Narrowed: a `var` pointer field of a `val` holder is
  followed like a `val` field, since nothing can assign it (closed table).
  The field of a `var` holder, which a method or a function may point
  elsewhere, stays open: joining the possible origins of the field confuses
  sibling lists (`list_pointer_field_sibling`), and no single origin is
  known.
- *A second holder of a `shared` handle in storage; a global written
  through a stored pointer; undeclared fields and interfaces crossing
  tasks (B7).* A literal element extracted from a freshly initialized list or the sole field of a memberwise object identifies its original immutable handle. A local raw pointer initialized from a global identifies the global in a straight-line helper. In both cases the checker compares the first conflicting integer-field accesses in a task and its starter. Other cases belong to the thread rule
  (`borrow_threads.c`, `thread_safety.c`) and need the storage or the
  pointer to be identified; an imprecise answer there reports a race
  that is not one.
- *Strict mode and stub formats.* The repository tracks no generated `.iron-stub`
  files. With the `shapes` library from `tests/integration/borrow_stub.sh`,
  three strict consumers each construct one object. With a format 1 header
  and no block stamps, all three get E0381 for missing block information.
  With the rebuilt format 6 stub (the current writer), `P` (no block) and
  `Clean` (fully verified `drop`) check successfully. `Res` still gets E0381
  because its `drop` reaches `broken`. Formats 2 through 5 give the same
  three verdicts as 6. Rebuilding removes the missing-block diagnostic for
  those first two programs. It cannot separate a private field type's block
  from its public container's stamp, or distinguish individual uses of that
  container. The over-count through a pointer field that stood here (#1445)
  is closed: see "A pointer runs no block of its pointee" below.
- *Foreign code.* Unchanged.

A guard kept in a field is no longer a gap: a guard may only be held by a
local, a parameter or a temporary (`E0386`, #1382).

### A pointer runs no block of its pointee (#1445)

The three walks that collect the blocks a value may run (`type_units` in
`borrow_reach.c` for strict mode and the fully verified fact, `type_blocks`
in `borrow_stub.c` for the stamps of a library's types, `type_blocks` in
`effects.c` for capabilities) followed `*T` and `*unchecked T` to `T`. A
function that only held, passed, stored or read through a pointer was
taken to run `T.drop` and `T.copy`: `E0381` under strict, a library `init`
that was not ` full`, a `drop` stamp and `//iron:caps blocks` on a type
with a pointer field, and `E0384` for a `//iron:caps none` function with a
pointer parameter. None of the walks follows a pointer now.

Why nothing is lost. A block of `T` runs when a `T` is destroyed, copied
or overwritten, and a pointer can do none of these without an expression
whose type is `T` or holds a `T` by value:

- destroying or copying the pointer, or a value that holds it, moves an
  address;
- a checked pointer reads fields and calls methods. `p.f` is an expression
  of the field's type and a method call is a call of the tree. There is no
  dereference of the whole value: `*T` is not assignable to `T` (`E0202`,
  `E0215`, `E0217`), and a pointer is not matched, destructured or
  iterated (`E0323`, `E0202`), nor indexed or used as its collection
  (`E0220`);
- an unchecked pointer also writes fields. The target `p.f` is an
  expression of the field's type (`strict_pointer_field_write`);
- `free` and `leak` take a `heap` binding, whose type is `T`; `Box[T]`
  names `T` as its type argument, which the walks follow;
- `Ptr.of`, `Ptr.cast`, `Ptr.offset` and `Ptr.diff` yield addresses.

A new operation that reads or replaces a whole pointee through a pointer
without an expression of the pointee's type would need an edge of its own.
Fixtures: `borrow_strict/accept_pointer_to_unverified_block`,
`strict_pointer_field_copy`, `strict_pointer_field_write`, the `links`
library of `borrow_stub.sh`, `caps/pointer_to_block` and
`compile_fail/caps/pointer_field_copy`.

### Closed gaps

| Case | Proof and fixtures |
|---|---|
| B1, places of a confined local aggregate (#1110) | Each element, field and entry of a local that is only appended to, indexed by constants, gone through, copied by value and, for a map, written by `put`, `remove` and `clear`, has an identity (`borrow_places.c`). An element holding one pointer keeps the `shared` object it surely points into; a handle stored in a place is a holder of its object until the aggregate ends; an entry with a `drop` is a use of what it borrows where it is destroyed. `shared_list_index`, `shared_list_element`, `shared_list_copied_out`, `shared_list_helpers`, `shared_element_last`, `shared_field_last`, `shared_field_returned`, `map_drop_entry`, `map_drop_overwrite`, `map_drop_arena` (traps), `shared_list_places`, `shared_holder_places`, `map_drop_entries`, `map_drop_sibling`, `rc_local_handles` (accepted). |
| B1, a pointer into a `shared` object kept in a list and read by a reduction | A local list that starts empty and gets exactly one append, as a statement of the function body, of a pointer into a field of a `shared` object (directly, through a function that returns its pointer argument, or through a function whose body is that `push`) stands for that one pointer, so it keeps the object's loans. Its only other uses must be calls of a function whose body sums a field over every element; `len()` is also allowed and is a use of the list. A second append, any other use or a closure drops the proof; a weak handle taken from the object does not, since it keeps nothing alive (a strong handle made from it later is not counted as a holder, as for a pointer held directly). `ptr_shared_in_list_released` and `ptr_shared_in_list_weak` (traps), `shared_list_release` and `shared_list_weak` (rejected, and accepted siblings with a second append, and with the reads and an upgrade before the release), `rc_local_handles`. |
| B7, concurrent uses of a handle loaded from a freshly initialized local, or a global written through its stored address | The worker and starter first access the same integer field, at least once for writing. A literal index into a list initializer or the single immutable field of a memberwise object identifies the handle. For a global, a helper first binds its raw address to a local and writes that field with an integer literal. Different objects, different fields and an intervening join do not establish a conflict. `thread_known_element`, `thread_known_field`, `thread_known_global` each have a trap and an accepted sibling. |
| B7, a read through a callee declared `globals(r)` without names | Nothing to infer: the unnamed form only comes from a written `//iron:summary`, which only the standard library may write (#1132), and a library stub only repeats what the library's build inferred. No function of the standard library has it, and `borrow_stdlib_gate.py` now fails when one does, so the library keeps naming its globals (`globals(r: g h)`). For a program's own declarations it remains a documentation matter. |
| B2, a task handle taken out of a list by a callee, and composed index functions | A function whose body is `return jobs[i].take()`, with `jobs` a list parameter and `i` a literal or a value parameter (its only other parameter), records the taken element; the caller treats `jobs[i]` with its own index argument as moved at the call, until its next assignment or other call. An integer function may now bind `val` steps and call other integer functions before its `return`, read callees first. `returned_list_task`, `composed_task_index` (rejected), `returned_task_live` (the index changes before the await), `composed_index_live` (different operands). |
| B2, a task handle taken out of a list by a callee that does more | The take may follow other statements, and may be bound by a `val` and returned after statements that do not name the list. Nothing before the take may return, defer code, start a task or make a lambda, so every way out takes the element, and what runs before it cannot change which element of the caller's list is then at the index. `returned_task_steps` (rejected: a take after a log line, and a bound take returned later; and an accepted sibling: a task put back at the index after the take, and an early return without a take). |
| B2, a take selected by a later test of the binding given for the callee's entry test | `task_take_param_test`: after `finish(jobs, run)`, which awaits `jobs[0]` when `run` is true, `if run { await jobs[0] }` is rejected (it panics when `run` is true). Accepted siblings: the `not run` branch and the `else` branch, a callee that ends the handle when its parameter is false, a refill before the test, and the binding declared again in a loop. The generated test's `tparam` case pairs the two branches. |
| B2, a take selected by a literal Bool argument and a repeatable index with an early return | `task_take_bool_argument` and `task_index_early_return` pair a rejected use with live sibling elements, correlated branches and an index that reads changing global state. The index proof permits an early return whose guard compares two integer formulas and whose result is another formula. |
| B2, a task handle ended by a callee in what it is given | A summary lists the places in its parameters whose task handle the body ends on every way out, by `await` or by `take()`: a parameter, fields of it or of the receiver, and at most one element at a literal or value-parameter index (`takes`, `borrow_takes.c`). A flow over the body keeps a place while nothing after the take uses its parameter; an assignment under it, a list change or a call that is given it drops the place (it may hold a new task), and a parameter a closure mentions or whose value goes anywhere but into a call that keeps nothing of it is not followed. A call to a function with takes becomes takes of the caller when the arguments are again such places, so the fact passes through wrappers. In the caller the call consumes the place like an `await` or a `take()` written there, and it stays consumed across other calls (a call that does more to the argument than take from it first forgets what was known under it). The older form, which only followed `return list[i].take()` in a two-parameter function and forgot the element at the caller's next call, is replaced. `consume_call_field`, `consume_call_awaited`, `consume_call_through`, `consume_call_method` (rejected; each panics at run time), `consume_call_live` (accepted: the place is given a new task, the take is on one path only, the index changes, another element is used). |
| B1, the last handle of a `shared` object released under a condition | The release of a local handle's object now marks what borrowed from it as dangling on some paths as well as on this one (`end_named_origin` used to keep only the definite fact for these columns, which the next join dropped). So that the correct `conditional` of `rc_local_handles.iron` stays accepted, the flow follows the conditions of a path (`cond_*` in `borrow_loans.c`, `iron_flow_run_assuming`): up to 8 conditions per function whose value cannot change between two tests (literals and plain values of a `val`, a non-`var` parameter or a loop variable under `not`, `-`, comparisons, arithmetic, `and`, `or`), each with two literals in the state. A row that dangles only by releases made where a literal held is qualified by it; entering a branch where the opposite literal holds clears it; a join keeps the qualification when each side that dangles has it; declaring a binding of the condition again forgets it. Other ends (scope, free, reset) are not qualified. `two_iterations` needed nothing: a new allocation at a site already forgets the loans of the older object (`forget_column`). `ptr_shared` traps: `shared_cond_release`, `shared_cond_other_test` (rejected; each stops with a stale pointer at run time on main), `shared_cond_paths` (accepted: the same test twice, a `val` test, a negation, `and`, the pointer taken again, a loop variable), `rc_local_handles`. The generated test's `rc_cond` is no longer a known gap. |
| B1, the last handle of a `shared` object released by a closure written at a call | A handle that a closure mentions was hidden: the closure could hold or release it at any time (`captured` in `borrow_rc.c`). A lambda written as an argument of a function whose summary says `calls` for that parameter and neither `to_result`, `to_param` nor `escapes` runs during the call only (`runs_during_call`), and the flow already runs its body at the call, zero or more times (`iron_flow_invoke_lambda`). A handle reached only through such lambdas stays followed, so the assignment in the body is a release at the call, a "may" fact like one under a condition. A closure bound to a name, kept by the callee or started as a task hides the handle as before. `shared_closure_release` (rejected; stops with a stale pointer at run time on main), `shared_closure_paths` (accepted: a closure that writes inside the object, a pointer taken after the call, a second handle, a kept closure). The generated test's `rc_closure` is no longer a known gap. |
| B3, a global interface variable replaced by a function that the method's closure calls | A written global of an inferred summary is marked when the function, or something it calls, assigns it as a whole (`g = v`), not only a field or an element. A call in the closure of a function so marked is reported like an assignment written in the closure, the same "may" fact: a conditional assignment counts. A function that reads the variable, calls one of its methods or assigns another global is not marked. `interface_replaced_by_callee` (trap), `structural_global_interface_replaced_by_callee` (rejected, through two functions and a condition), `interface_replaced_by_callee` (accepted). |
| B1, a borrowed guard passed to a helper that does more than forward it | A `MutexGuard` or `RWWriteGuard` parameter is lent, not copied, so what the body stores through it is a fact about that parameter (`p>g`), and the caller adds it to the guard's lock. When the body's last statement is the store (a `set`, or a call with `replaces(p>g)`) and nothing before it returns, defers, spawns or makes a lambda, every way out passes the store, and the helper keeps the exact `replaces(p>g)`. Any other body only adds. `guard_helper_store` (trap, rejected with a helper that returns early before its repair, and an accepted sibling that repairs the lock through a helper that logs first). |
| B1, a borrowed guard forwarded through helpers | A helper whose body is one call that hands its guard and pointer parameters to a function with the exact relation `replaces(p>g)` inherits that relation, in either parameter order. Helpers are read callees first, so a chain of forwarders keeps it. `guard_forward_store` (trap, rejected, and an accepted sibling that repairs the lock before reading it). |
| B1, a `shared` handle released by a callee that assigns its `var` parameter | `releases(a)` is read off a body that is the single assignment of a new `shared` allocation to the `var` parameter, with no mention of the old handle on the right. The caller then drops that holder after the call, and a pointer into the object is stale if the local was its last holder. A copy of the handle, a weak handle taken in the caller, or a conditional call keeps the proof from applying. `ptr_shared_released_by_var_param` (trap), `shared_var_release` (rejected, and an accepted sibling with a conditional release and a second holder). |
| B2, a resource consumed through a whole `var` parameter | `consumes(a)` is inferred for a `var` parameter that every returning path, deferred statements included, leaves consumed by a direct call to a function whose summary consumes it. An assignment or any later call on the path drops the fact, since either may repair the value through another name. The caller treats the argument as consumed until its next assignment or call, and a consumed value passed on to another `var` parameter is not a use, since that callee may assign it first. Interface signatures and generic templates do not join `consumes` from their implementations: the fact belongs to a definite callee. `resource_var_exit` (`defer` and early return), `resource_var_live` (a conditional consume, a deferred repair, a reassignment), `image_owner_replacement`. |
| B4, a callback given the address of a directly constructed local value or a list element | `calls-local(f i)` records zero-based callback argument `i` for a straight-line invocation. A callback that directly stores that argument in a global is E0378. `callback_stores_local`, `callback_pointer_sources`. |
| B1, a guard variable reassigned to another lock | A store follows the lock if every path gives the guard that identity. `guard_changes_lock` (trap and accepted sibling), `guard_near_misses`. |
| B3, list held through an immutable pointer field | A local holder initialized by a direct pointer store names the original list of an object constructed in place. `list_held_through_pointer_field`, `list_pointer_field_sibling`. |
| B3, list held through a `var` pointer field of a `val` holder | The same holder, when its field is `var`: a `val` binding's field cannot be assigned (E0234), changed by a method (E0235), handed to a `var` parameter (E0267) or written through a pointer (pointers are read-only), and a copy is another value, so the field still holds what the `init` stored. A `var` holder is not followed: a method or a function may point the field elsewhere. `list_held_through_var_pointer_field` (trap), `structural_var_pointer_field` (rejected), `list_var_pointer_field_near_misses` (accepted: a sibling list changed, a `var` holder whose method or a function points the field elsewhere). The generated test's `iter2` area iterates such a field (`ptrfield`); a `var` holder whose method points it is the known gap `ptr_field_set`. |
| B1, B3, B4, a callback installed on a local keeper and run later | `calls(self.cb)` describes a method that forwards its arguments in order to its receiver’s callback. A direct setter identifies the field. The same lambda must reach invocation on every incoming path. Passing on the keeper, capturing it, or storing it in a collection loses the proof. `keeper_runs_reset`, `keeper_runs_list_change`, `keeper_runs_global_store`, `keeper_replaced`. |
| B1, a captured `var` whose closure is a part of a local list or object | A lambda stored in a place of a local (an element of its list literal or of a `push` that is a statement of the list's own block or of plain blocks nested in it, a field of its positional construction) whose parts are only called (`fs[0]()`, `h.cb()`) is held by that local and nothing else: the cell it shares ends with the local's block, and a pointer into it read after that block is stale (`aggregate_scope` in `borrow_loans.c`). `loan_cell_kept_in_list` (grown in a nested plain block), `loan_cell_kept_in_field` (rejected), `ptr_cell_kept_in_list` (trap), `ptr_cell_kept_in_list_pushed_in_if` (a known gap: grown under a condition, the list has no places), `cell_kept_in_aggregate_near_misses` (accepted: read while the list lives; the list copied out or passed on; an element or field read out as a value; the object used in a closure). |
| B1, B3, B4, a closure read from a field of a local and called | `h.cb()` on a function-typed field of a local object runs the lambda that every path to the call stored there: the argument of a positional construction or of an `init` whose body is `self.cb = f`, `h.cb = lambda`, or a direct setter. Any other use of `h` (a method that is neither a setter nor a forwarding runner, being handed on, a mention in a closure) loses it, as for a keeper (`iron_borrow_field_call_lambda`, `borrow_callorder.c`). The lambda then runs in place, as one a keeper runs. `loan_field_closure_reset` (rejected), `closure_field_runs_reset` (trap), `closure_field_list_near_misses` (accepted: the field replaced first, the value allocated after the call, the holder handed on). |
| B3, B1, a function that changes more than 48 lists (#1724) | What a function changes was a list of at most 48 entries, and a change found after the 48th was dropped: a loop over that list, or a pointer into a `shared` object whose handle the function assigned after 48 list changes, was accepted and stopped at run time. The list has no limit now (`add_effect` in `borrow_structural.c`; entries are found by hash, so a function that changes thousands of lists costs no more per entry). Nothing replaces the limit: a function over it is not taken to change everything, each list is still told apart. `structural_many_globals`, `structural_many_fields`, `structural_many_through_callers`, `loan_rc_released_after_many` (rejected; each stops at run time when the checker is off), `many_lists_other_iterated` (accepted: the loop is over a list the function leaves alone). The generated test's `wide` area (`prog_fuzz_borrow_wide`, seeds of its own) draws 40 to 119 lists as globals, fields of the receiver, of a `var` parameter or of an object in one, changed by one function, by helpers that share them out, by a chain of helpers or by two functions that call each other; a break that is accepted and a near miss that is rejected both fail. |
| B1, the only handle of a `shared` object assigned by a method of its holder (#1737) | `h.renew()` with `renew` assigning `self.r`, the single handle field of the local `h`: the release by a callee was looked for in the arguments of a call and not in its receiver (`rc_released_by_call`, `borrow_loans.c`). The receiver is one more argument there, for the pointer that is stale after the call and for an argument that points into the object while the method runs. `loan_rc_released_by_method` (rejected; stale pointer at run time when the checker is off), `loan_rc_released_by_method_under_argument` (rejected; the run is kept safe by the handle the call itself holds, as for `loan_rc_in_use_by_call`), `rc_handle_method_near_misses` (accepted). Drawn by the `wide` area as well (`self`, `release`). |
| B1, a closure read from a local list by a constant index and called | `fs[k]()` on a local list that has places (its literal, then `push` statements of its own block; see "Places of a local aggregate"), where the value stored in element `k` is written as a lambda (`list_element_lambda`): that lambda's arena resets and restores apply, as for a `val` that holds it. `loan_list_closure_reset` (rejected), `closure_list_element_runs_reset` (trap), `closure_field_list_near_misses` (accepted: another element called, an element read into a binding). |
| B1, a pointer to a captured value kept by the enclosing function | Taking the address of a stack value captured by copy borrows the invocation frame. Returning from the lambda ends the loan, even if the closure is still held. `closure_copy_ends_at_return`, `closure_copy_live`. |
| B1, a captured variable kept by a function variable in an outer block | The cell ends no later than the block of its last confined holder. Reading before that block ends remains valid. `cell_outer_holder_ends`, `cell_outer_holder_live`. |
| B1, a borrowed guard passed to a helper that directly replaces the guarded pointer | The helper inherits the store and replacement facts. The caller knows which lock its guard represents and may repair that lock before reading it. `guard_parameter_store` (trap and accepted sibling). |
| B2, division and integer function calls in a handle index | The same direct function called with equal stable operands has the same result when its body returns a single arithmetic expression over integer value parameters and literals. A write to an operand invalidates the slot. `consume_element_integer_call`, `integer_call_indices`. |
| B1, a pointer into the value of an interface place, read after the place takes another value (#2124) | The place handed to the method gets a column of its own for the value it holds, which the result and whatever the callee stores carry; the changes B3 computes for operands end it (an assignment of the place or of a place around it, a moving method of an inline array, a callee, a function value, another name of the object). See "A pointer into the value of an interface place". `payload_*` (49 rejected), `payload_near_misses`, `payload_operand_near_misses`, `prog_fuzz_borrow_ifacepay`. Left: a pointer another function made (#2278); an unbound view, a `defer` of the callee, a global initializer (#2340). |

Two decisions remain: unique `shared` handles and a `sendable` bound. The rest are extensions of
what is there, and each can be judged the way the others were: write the
program, see it fail at run time, add the rule, and let the trap and
acceptance corpora say whether anything correct is now rejected.

## Dropping run-time checks

`elide_checks = "on"` (or `--elide-checks`) lets a release build drop the
run-time checks that stand for borrow rules in fully verified code (manual
6.9.16, #1133). Nothing is dropped today: no rule is eligible.

**Where it happens.** `src/lir/elide_checks.c`, a LIR pass run once inside
`iron_lir_optimize`, after the generation-check elision of
`POINTER-SAFETY.md` I6 and before inlining info is gathered. It removes
`GENCHECK` instructions, the `$iter_pin`/`$iter_unpin` pair of a `for`
loop over a list, and the receiver and interface pins of a call
(`pin_gen_recv`, `pin_iface_recv`). It does nothing else: bounds checks,
element and `var` argument pins, `shared` retains and the pointer layout
stay. A LIR function knows the declaration it was lowered from
(`source_decl`), which maps it to its `Iron_BorrowFunc`. The CLI turns it on
(`iron_lir_set_verified_elision`) only for a release build that is not a
test, debug, unoptimized or library build, and a build that may drop
checks disables the borrow cache, so every result it uses was computed by
that build (`Iron_BorrowFunc.loaded` stays false; the pass refuses a
loaded result anyway).

**Function conditions** (`compute_elidable` in `borrow_reach.c`, stored as
`Iron_BorrowFunc.elidable`, with `elide_blocker` saying why not). A unit is
clean when it has an Iron body, is `verified`, its analysis is complete,
it is not a library unit, it starts no task and calls no built-in function
whose signature carries more than plain values; a bodiless function is
clean only with plain types and no declared summary. A function or method
is elidable when it and everything it can reach is clean, and it is not
fed: neither called by a unit outside the claim (or one fed itself), nor
its value taken, unless its inputs are all plain; and it reads no global
that code outside the claim may write. Plain is `elide_type_plain`:
numbers, `Bool`, `String`, SIMD values, and objects, enums, tuples and
nullables of plain types. Lambdas, task bodies and global initializers
are not elidable.

**Rule conditions** (`src/analyzer/borrow_elide.c`, `k_rules`). Each rule
has a flag, `eligible`, and a `blocked` text that `--report-borrow`
prints. A check is dropped only when every rule it stands for is eligible:

| Check | Rules |
|-------|-------|
| `pointer` (a `GENCHECK` on a `*T`) | B1 B2 B4 |
| `heap` (a `GENCHECK` on a heap handle) | B1 B2 |
| `arena` (a `GENCHECK` on an arena handle) | B1 |
| `loop-pin` (`$iter_pin`/`$iter_unpin`) | B3 |
| `receiver-pin` (`pin_gen_recv`) | B1 B2 |
| `interface-pin` (`pin_iface_recv`) | B3 |

A rule may be marked eligible only with all three of:

1. **No open gap.** Nothing in "Not followed" or #1110 lets a program
   that breaks the rule be stamped `verified`.
2. **The reference model agrees** (#1130) with the checker on the fuzz
   corpus for that rule.
3. **The run-time oracle is silent** (#1124): no run-time check that
   stands for the rule fired in a function stamped `verified`, over the
   agreed fuzzing history.

The change that flips a flag records that evidence next to it. A gap
reopened later turns the flag off again.

| Rule | Eligible | What it needs |
|------|----------|---------------|
| B1 a loan does not outlive its origin | no | close #1110's gaps: a closure read from a field, a parameter or a list; a `shared` object with more than one handle; a captured cell in aggregate storage used other than by calls; a pointer into a `shared` object kept in a list; a drop value in a generic container. (A stored guard is no longer a program: `E0386`.) Then #1130 and #1124 |
| B2 a consumed binding is dead | no | close #1110's gaps: a task handle a callee ends on some paths only or at a computed index, or indexed by a general function; a lambda kept by a function value or a bodiless function. Then #1130 and #1124 |
| B3 no structural change while borrowed | no | close #1110's gaps: an interface variable replaced during one of its methods; a list reached through a mutable pointer field, an opaque constructor or a function value. Then #1130 and #1124 |
| B4 long-lived places hold only static loans | no | field-specific results of opaque constructors and callees; origins in a list with mixed elements; a lambda storing its own parameter in a global. Then #1130 and #1124 |
| B5 raw memory stays in vouched functions | no | no open gap; #1130 and #1124. No check stands for it alone, so it gates nothing yet |
| B6 initialization | no | no run-time check stands for it (E0314 is an error in every build), so it has nothing to drop |
| B7 threads | no | close #1110's gaps: a second holder of a `shared` handle in storage; a global written through a stored pointer; undeclared fields and interfaces crossing tasks. Until then a function that can reach a task keeps every check whatever the flags say |

**Differential oracle.** `tests/oracles/elide_parity.sh` (ctest
`test_elide_parity`, label `oracle`) builds every runnable fixture of
`tests/integration/{v4,algorithms,borrow_accept,composite}` as a release
build with every check and with `--elide-checks`, and requires the same
output and exit status. It runs `ironc_elide_measure`, a second binary of
the same objects built with `IRON_ELIDE_MEASURE`, whose
`IRON_ELIDE_FORCE=rules` takes every rule as eligible so the pass and the
function conditions are exercised while no rule is. `ironc` and `iron`
ignore that variable: the switch is compiled out of them. A fixture that
differs for a checker gap goes into `tests/oracles/elide_parity_known.txt`
with the gap named; the list is empty. With `ELIDE_FORCE=all` (every
check dropped in every function) the oracle shows what the function
conditions keep: 91 fixtures then behave differently (programs written
to trip a run-time check), and every one of them behaves the same under
`rules`, where the function conditions keep those checks.

**Potential gain** (`scripts/bench_elide_checks.py`, the 142 problems of
`tests/benchmarks/problems`, 9 interleaved runs each, December 2026):
almost none. After the optimizer's own elision (`POINTER-SAFETY.md` I6)
and the pruning of loop pins, the generated C of 141 problems has no
check this pass could drop, even with every check dropped everywhere
(`IRON_ELIDE_FORCE=all`): their C is byte for byte the same. The one left,
`json_vector_dom`, keeps 7 checks; with every rule eligible 1 of them goes
(the other 6 are in functions that fail the function conditions), and its
best time moves from 22.79 ms to 22.44 ms (1.5%, inside the run-to-run
noise); with all 7 gone, 22.68 ms. Geometric mean over the suite: 0.9999
of the checked build with every rule eligible, 1.0000 with every check
dropped. The suite is mostly value types and lists, whose bounds checks
are not this pass's to drop. Pointer and heap heavy code gains more in
check count: in the oracle's fixtures the C differs in 210 programs with
every rule eligible, but none of those is a timed benchmark. Until a
workload shows otherwise, the case for making a rule eligible is not
speed on this suite.

## The editor

The language server runs the same pass (in-memory cache, no disk). A
violation's second location is sent as `relatedInformation`
(`src/lsp/facade/diagnostics.c`), hover on a function shows its stamp, `(fully)` when it is fully verified,
and, when it is not the default, its summary (`src/lsp/facade/hover.c`, read
from the analysis through `IronLsp_CompileRequest.borrow_out`), the
`//iron:` completions include `borrow`, `noborrow` and `summary`, and
`E0374` has a quick fix that inserts `//iron:noborrow`
(`quickfix_borrow_raw.c`). `E0375` to `E0380` offer the verified fixes
below (`quickfix_borrow_verified.c`).

## The loan path and verified fixes

A violation carries its loan path (`Iron_BorrowViolation.steps`, roles
`creation`, `origin`, `end`, `use`, `related`). A rule notes the steps it
knows with `iron_borrow_note_step` before it reports (B1's `note_path`: the
binding that takes the borrow and the binding whose storage ended); the door
adds the violation's own span and its related span in the role they play
for that code (`build_steps` in `borrow.c`). The path is stored with the
violation in the cache (table format 2), so a replay shows the same path,
and reaches `Iron_Diagnostic.steps`.

`borrow_fix.c` turns a path into candidate edits (move an ending statement
after the use or to the end of its block, remove a second `free`, declare
the origin before the value that borrows it, lift a bare block's locals into
the enclosing block, declare the origin before the `if` or `in` block it
ends with, iterate or pass `xs.copy()`, bind a lent element to a local
first, move an `await` before the code that races with the task, vouch for
raw memory). Beyond those shapes, the path's events give candidates by
where they sit (#1153): for two events in different statements of one
block, `gen_reorder` moves the earlier statement after the later one, the
later one before the earlier one, a `free`, call or assignment to the end
of the block, and hoists the innermost call or `await` holding the later
event into a local before the earlier one; `gen_task` awaits a task the
path runs through before the first event after it starts (hoisting or
moving its `await`), or, never awaited, at the end of its block or before
that event. A statement moves only past statements that neither read what
it writes nor write what it reads (`independent`: declared and assigned
bindings, and the receiver and arguments of every call, against the names
the other statement's text mentions; `len()` of a list or map only reads).
A step is placed by where its span starts, and a statement's span is kept
before the next statement (`stmt_span`), since the span of a declaration
that ends in a field access or an `await` can run into the next line.
Candidates are tried cheapest first, at most
`IRON_BORROW_FIX_MAX_TRIED` (8) per error, stopping once
`IRON_BORROW_FIX_MAX_OFFERED` (3) have passed, and a candidate whose edits
equal an earlier one's is dropped. It never offers one it has not checked: the edit is applied
to the file in memory and the program analyzed again through a callback,
`ironc check`'s (`check.c`, which also rebuilds a packed package source)
or the language server's (through the facade, CORE-22). The candidate
passes when the error is gone, no error is new (compared by code and
message) and no package function went from verified to unverified, which
covers callers whose results read the edited function's summary.
`tests/integration/borrow_fixes.py` (`test_borrow_fixes`) applies every fix
offered for the traps of `tests/compile_fail/borrow`, checks each edited
program again, and pins the JSON of `tests/integration/borrow_fixes/`.

Each candidate also carries a behaviour label (#1163, manual 6.9.14):
`keeps-behaviour`, `changes-effect-order` with `order` naming the effects,
or `vouch`. The generators set it just before `add()` (`Cands.behaviour`
and `.order`, taken and cleared by `add()`; unset means
`changes-effect-order`). `move_after` and `move_before` label a move inside
one block with `label_move`, and a declaration lifted out of an `if` or `in`
body with `label_lift`; `hoist_as` and `gen_bind` use `label_hoist`, where
the code crossed is the statements in between and the part of the target
statement evaluated before the hoisted expression. Each side is summarized
by `eff_of` into an `Eff`: capabilities (`caps` of the callee
declarations from `effects.c`, the `block_caps` of the types whose `drop`
and `copy` blocks run, `io` and `panic` for the built-ins), synchronization
(`spawn`, `await`, a parallel `for`, a method of a `Channel`, `Mutex`,
`RWLock`, atomic, `Pool` or task handle, a lock guard's declaration), a
check that may stop, a call whose effects are unknown, a `while` loop,
reads and writes of state other code reaches, pointer uses, and in-place
overwrites. A call into an Iron function adds the summary of its body
(`eff_body`, memoized, recursion and depth past 6 meaning anything).
The blocks a value runs are read from its type by `type_blocks_caps`
(#1622): through lists, optionals, tuples, `shared` and `weak` handles, the
payloads and type arguments of an enum and the elements of a built-in
container, with a set of the types met and no limit on depth, adding the
`block_caps` of each object (which counts the blocks the types of its
fields name; `effects.c` sets it on every object, those of the standard
library and of a library's stub included, and an object it did not see has
every capability) and following its fields for what `block_caps` does not
count. What the type does not name: a value of an interface runs the blocks of the objects
that implement it (`interface_blocks_caps`), a function value those of
what the closures written anywhere in the program capture and do not
borrow (`closure_blocks_caps`), a value of a type parameter those of every
object. With a library linked the three have every capability, since a
stub does not declare every type of its library.
`tests/integration/borrow_fix_labels.py` (`test_borrow_fix_labels`) pins
the labels of the `fix_label_*` traps, both ways.
`label_order` keeps the behaviour only when neither side synchronizes, no
binding conflict exists (`conflicts`, the same test as `independent`; a
pair of events of the loan path is exempt, since their order is the fix),
no closure on one side may read what the other writes, no pointer on one
side may see an overwrite on the other, and one side is inert. The ranking
puts `keeps-behaviour` before other fixes of the same cost (`fix_after`),
and the language server prefers the first fix only when it keeps the
behaviour. `tests/integration/borrow_fix_behaviour.py`
(`test_borrow_fix_behaviour`, labels `borrow` and `ordering`) builds each
trap with a `keeps-behaviour` fix before and after the fix with the check
off, runs both, and requires the same output (the output up to the stop,
when the program before the fix stops at the check the error is about).

## Why a loan is live: `--why`, `--why-summary`

`iron_borrow_why` (`borrow_loans.c`, declared in `borrow_why.h`) analyzes
one function again on a finished check, with a probe in the loan client:
the state of the first event of the final pass after the line that is not
in a block the line is outside of (the state right after the line), or
failing that the last event before it, and where each row last got its
loans (`probe_set`, on a declaration and an assignment). Rows with loans
that are in scope and read later (an identifier after the line, a `defer`
registered before it, a `drop` block at the end of the block) are the live
loans; closures and tasks add the locals they capture by reference and the
loans of what they copy. A loan is named by the place its row stands for
(`place_of`): a field row is `t.p` (and a report on it says `t.p` too,
`row_name`); a binding whose type can hold a pointer in one slot only is
that slot (`sole_slot`, `h.p`), as `ambiguous_fields` reads a projection
from it; a binding with field rows is listed field by field, and as a whole
only for loans none of its fields holds; any other binding that can hold
pointers in several slots is marked `whole`. B1's creation step says the
same (`note_path`). With a column, `why_point` moves the probe to the end
of the innermost call or statement under it, and the closure is the one
that holds the column itself; the language server's `iron.borrowWhy` takes
the cursor's character as a third argument and turns it into that byte
column. Every other function's summary and result come
from the finished check, so on a warm package only that one function is
analyzed again. `iron_borrow_why_summary` (`borrow_why.c`) walks a
summary's facts to their `cause` statements and, when the statement is a
call, to the callee's fact for the argument that carries the parameter.
The language server uses both for the hover of a borrow error and for the
`iron.borrowWhy` and `iron.borrowWhySummary` commands
(`workspace/executeCommand`). `tests/integration/borrow_why.py` pins the
JSON answers for the fixtures of `tests/integration/borrow_why/`.

The commands answer from one analysis the server keeps
(`ilsp_facade_analysis_acquire`, `lsp/facade/compile.c`) with the text it
was made from: the URI and the whole source analyzed, the package's other
files and the stdlib prelude included, read again for each request and
compared byte for byte. The editor's analysis reads nothing but that text
(no stored results, no `iron.toml` settings, no comptime file reads), so
the same text gets the same analysis and only the one function is
analyzed again; any other text replaces it. From the command line `--why`
runs the front end; what made a warm `iron check --why` slow on a package
was the stdlib prelude, which prepended each module to the whole source
and lexed all of it again for every module it asked about (about a third
of the 125 ms a warm `--why` took on `apps/inventory`); it now lexes each
part once and joins the parts once (`stdlib_prepend.c`). What is left is
the front end (type checking runs twice in a package with generics, about
20 ms each), the borrow pass on stored results (about 25 ms: summaries,
keys, the functions analyzed again) and the passes after it; `--why`
itself takes well under a millisecond. `tests/integration/borrow_why_time.py`
(`test_borrow_why_time`, a performance check run by hand with
`scripts/perf_manual.sh`, #1825; in the suite the same script is
`test_borrow_why_lsp` and asserts no time) times `iron check --why` on
`apps/inventory` and
`iron.borrowWhy` on an unchanged document against work timed in the same
rounds, since a shared machine is several times slower than an idle one:
a fixed piece of Python work (about 23 ms idle; `--why` may take 5 times
it, about 2.8 now, and `iron.borrowWhy` half of it, about 0.2 now; four
times that with sanitizers) and a warm plain `iron check` (`--why` may
take 1.5 times it, about 1 now). Each is the fastest of nine rounds.

## Witnesses: `--emit-witness`

`cli/borrow_witness.c` builds the program (a file, or the packed source of
a package with `--packed-source`) with the hints that enable the checker
blanked out and `--borrow-audit` on, runs it once with
`IRON_PANIC_FORMAT=json` and reads the `borrow_audit` line (function and
rule, `runtime/iron_panic.c`), then once in text for the panic message.
Processes are `posix_spawn` with a poll for the time limit, or
`CreateProcess` with `WaitForSingleObject` on Windows. `check.c`
(`witness_pass`) marks confirmed the first borrow-check error of that rule
in that function, or failing that one whose function reaches the stopping
function through calls (or is reached by it, four calls deep at most;
`iron_borrow_callee_of`) or names the type of a stopping `T.drop`. Each
error still open in another function than `main` then gets its own runs:
every test that reaches the function (`reachable`, a search over the
resolved calls; one `--test` build per test, run with `--iron-test <n>`,
reused by the other errors), then a harness (`iron_witness_harness`: a
`main` appended to the function's file, the program's own `func main(`
renamed in place so lines keep their numbers). A test or harness run
confirms only a stop in the function or one it calls, never in its
callers, which are the test or the harness. A run confirms one error. An
error with no run says "not reachable" with the reason the harness gave.
With a directory, `check.c` stores the trap, its `.expected` and the
runnable sibling (`iron_witness_program_text`: with the harness, when one
confirmed it) under `witness/` for a single file (`run_tests.sh` skips
`witness/` in `compile_fail`). `tests/integration/borrow_witness.py`
(`test_borrow_witness`) checks every trap of `tests/compile_fail/borrow`,
records the confirmed ones in `tests/integration/borrow_witness/
confirmed.txt` (none may be lost), runs the stored runnable witnesses, and
checks that `--emit-witness=DIR` stores all three files. A lost trap prints
each error's reason and exit code; one whose build or run was killed at its
time limit (`timed_out`, `run()` returns `RUN_TIMED_OUT`) is checked again
alone, and if it times out again the gate fails with "could not run" and
exit status 2 instead of "no longer confirmed" (exit 1).
`tests/integration/borrow_witness_runs.py` (`test_borrow_witness_runs`,
Windows included) checks a package whose errors are confirmed from `main`,
a test and a harness, a single file with a harness and a "not reachable"
error, and a stored harness run.
