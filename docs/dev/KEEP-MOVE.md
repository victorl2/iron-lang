# A copy made to keep an argument the caller drops is a move

Issue #2034. Code: `src/lir/keep_move.c` (the pass), `src/hir/hir_to_lir.c`
(marks the copies, lowers a function a second time), `src/cli/build.c`
(turns it on). Tests: `tests/integration/keep_move/`, `tests/fuzz/keep_move_fuzz.py`.

## What it is for

A parameter is lent: the caller owns the argument and drops it. A callee
that keeps the value writes the copy:

```iron
func add(r: Row) { self.rows.push(r.copy()) }

t.add(make_row())
```

That is the convention of the language and of the standard library, and
it stays. But here the caller's argument is a temporary. The program
allocates a second row, copies every cell, and frees the first one as
soon as the call returns. The pass makes that copy disappear: the row the
caller made is the row the table keeps.

It is an optimization. It adds no rule, accepts and rejects the same
programs, and no program prints, returns or drops anything different. A
program cannot ask for it and need not know about it. What a programmer
can rely on is in the manual (section 6.8, "A copy made to keep an
argument").

## The three questions

### 1. When is the caller's argument dead after the call?

The argument must be a value the caller owns, drops itself, and does not
touch between the call and that drop. In LIR, before SSA construction:

- The argument is `load X` of a plain local slot `X` (a binding of the
  caller), or a fresh value (a call's result, a construction, a list
  literal) stored once into a temporary slot `X` in the same block.
  A field, an element, a global, a captured variable and the caller's own
  parameter are none of these, and are never handed over. The slot has
  exactly the parameter's type (an object passed where its interface is
  expected is converted on the way, and is left alone).
- On every path from the call, the drop glue of `X` is reached before
  any instruction that reads the value and before the function returns
  (`km_dead_after`). The drop is the evidence that the caller owns the
  value: a slot that is not dropped (a `var` parameter's alias, a value
  that was moved out with `take()` under a flag, a lent element) fails
  this test.
- Nothing else can reach the value. The pass computes the set of values
  of the caller through which the bytes of `X`, or anything read out of
  them, can be reached (`km_reach_run`): loads of the slot, fields and
  elements read out of it, results of the runtime's accessors, slots
  those were stored in. The argument is refused when any of them is
  stored outside a local, set as a field or an element, returned,
  captured by a closure, given to a task or a parallel loop, has its
  address taken, is a pointer, a view or a function value, is dropped or
  copied in place under another name, or is passed by address to a
  function that may make a pointer (a whole-module fixpoint over
  `ADDR_OF`, pointer instructions, closures, tasks, indirect calls and
  foreign functions, `km_compute_may_addr`).
- The call is given the value once (`t.pair(a, a)` lends).
- The copy that made `X` the owner stays in the program. An argument read
  from a place the caller does not own (a global, a field, an element) is
  copied into a slot of the caller only because the callee may change that
  place (`call.hold_for`, #2050), and `iron_lir_hold_lent_params`, which
  runs after this pass, takes the copy and its drop out again where the
  callee changes no such place. The slot then has the bytes of the place
  and owns nothing: an owning form that took them freed the buffers of the
  place a second time (#4253). So the pass asks the same question
  (`iron_lir_callee_hold_stays`). Where the copy would go, the argument is
  lent and the callee makes the only copy; where it stays, it is handed
  over, and `hold_for` is cleared so that no later pass takes it out.

A local that is handed over in a loop body is a new local each round. A
local passed to two calls is lent to the first and handed to the second.

### 2. When can the callee's copy become a move?

"Copy the parameter, then the caller drops the original" and "take the
original" must be the same program. They differ in three ways a program
could see, and each is excluded:

- **Code the copy or the drop runs.** A `copy` block, a `drop` block and
  a method named `copy` are the program's code. The pass applies only to
  *quiet* types (`km_quiet`), whose copy and drop run none: integers,
  floats, `Bool`, `String`, lists and fixed arrays of quiet types,
  optionals and tuples of them, enums whose payloads are all quiet, and
  objects of the program or the library (an instance of a generic object
  included) that are not `nocopy`, extend nothing, have no `drop` or
  `copy` block and no method named `copy`, and whose fields are all
  quiet. The glue of an enum with payloads switches on the tag and
  copies or frees the payloads of that variant; a payload that is the
  enum itself lies in a box of its own, which the glue copies and frees.
  A cleared enum has tag 0 and payloads that hold nothing, so dropping
  it frees nothing whatever variant 0 is. An interface value is quiet when every
  object that implements the interface is. For these the copy glue only
  allocates and copies bytes, and the drop glue only frees.
- **Something a second value could observe.** A `shared` or `weak`
  handle is not quiet: with the copy, the object the handle points to
  has one more owner between the copy and the caller's drop, so a `weak`
  handle upgraded in that window, or a `drop` block of the object, could
  tell the two programs apart.
- **The order of a table.** A map or a set is not quiet, and cannot be
  while its copy is what it is: `Map.copy()` builds a new table sized
  for the entries and puts them in again, so the copy may list its
  entries in another order than the original (another capacity, no
  deleted slots, other collisions). The manual leaves the order
  unspecified, but a program that prints a map it was given would print
  it differently with the pass and without it, and an optimized and a
  debug build would disagree. Handing a map over needs a copy that is
  the same table slot for slot; that is a change of the runtime, not of
  this pass.
- **Order.** The drops of a quiet value free memory and do nothing else,
  so their order relative to other drops cannot be seen. That is why the
  pass does not have to prove anything about drop order, and why it is
  limited to these types instead.

A hold with a key (`$match_hold(place, key)`, which a function places
around a call that may change the place a lent enum or interface value
was read from) keeps the bytes of the value in the key's slot and lets
go of its lists from there. The key is therefore the value too, for
both analyses: the `$match_unhold(key)` after the call reads it, so a
local passed while it is held this way is lent.

Inside the callee, a copy of parameter `p` is a hand-over site when
`hir_to_lir` marked it as a copy of the whole parameter
(`call.param_copy`, set for `p.copy()` where `p` names the parameter
itself: not a field of it, not a narrowed or shadowed name), the
parameter is taken by value, and no instruction that reads the
parameter, or a value read out of it, can run after the copy
(`km_param_sites`, a walk of the control flow graph from the copy). So
in `push(r.copy()); push(r.copy())` only the second is a site, a copy
followed by `return r.cells.len()` is not one, and a copy in a loop is
not one. A `defer` block, a closure or a pointer that reads the
parameter makes the same reach analysis as in the caller refuse it.

**Passing it on.** A call that gives the whole parameter, by value and
once, to a function of the module whose parameter has a hand-over site
is a hand-over site as well, under the same condition: nothing reads
the parameter, or a value read out of it, after the call
(`km_forward_arg`).

```iron
func wrap(r: Row) { self.add(r) }                 -- hands on
func count_and_wrap(r: Row) -> Int {              -- reads before: hands on
    val n = r.cells.len()
    self.wrap(r)
    return n
}
func wrap_and_count(r: Row) -> Int {              -- reads after: lends
    self.add(r)
    return r.cells.len()
}
```

In the owning form of `wrap` the value is `wrap`'s to give, exactly as a
temporary is a caller's: the call goes to `add__own`, and `wrap__own`
clears its slot after the call, as any caller does. Its drop before each
return then frees nothing, and on a path that did not pass the value on
it destroys it. The argument for a chain is the argument for one call,
applied at each link: between the moment the last function keeps the
bytes and the moment each function above it clears its slot, the only
code that runs is the rest of the functions below, none of which reads
its parameter after its site, and none of which can reach a slot above
it (that is what the reach analysis of each function proved).

**The hold around the call.** A function that passes on a list it was
lent pins the list's buffer for the call, and one that passes on an
enum or an interface value may hold it (the keyed hold above):

```
  call $hold_pin(%names)                 call $match_hold(%c, %key)
  call table_name_all(%self, %names)     call sink_keep(%self, %c)
  call $hold_unpin(%names)               call $match_unhold(%key)
```

The hold exists because the function was lent the value, and the callee
could run code that changes the place it came from. The owning form
owns the value, and was given it by a caller that proved nothing else
can reach it; a parameter cannot be changed through its own name
(`E0266`). So in the owning form nothing the callee runs can touch what
is held: the hold never stops anything there, and would be wrong to
keep, since the callee now keeps the very buffer it pinned (the first
version of passing on left an interface value's lists pinned for good,
which the fuzzer found). The owning form therefore leaves the pair out
(`km_forward_hold`), and the read by the end of the hold does not count
as a use after the call. A hold in any other shape (begun in another
block, ended somewhere else, a key used twice) makes the call lend.

A function that passes the parameter to itself in the same position
(`insert` going down a tree) hands it to its own owning form; it has an
owning form only when it also keeps the value somewhere. A parameter
that comes back to a function through other functions is lent at the
call that closes the cycle: the answer for the callee is still being
worked out there, and the refusal is remembered (`denied`) so that the
function lowered again is read the same way.

### 3. How do the two meet?

The callee is compiled a second time, as an *owning form*
`f__own<mask>` (the mask says which parameters it owns). It has the C
signature of `f`: there is no new calling convention.

```
func @table_add(self, r)                func @table_add__own2(self, r)
  %s = alloca Row "r"                     %s = alloca Row "r"
  store %s, %r                            store %s, %r
  %t = alloca Row "__copy"                %t = alloca Row "__copy"
  store %t, %r                            store %t, %r
  call $copy(%t)                          store %s, null        <- no copy
  %v = load %t                            %v = load %t
  call push(%rows, %v)                    call push(%rows, %v)
  ret                                     call $drop(%s)        <- nothing left
                                          ret
```

and the caller:

```
  %a = call make_row()                    %a = call make_row()
  store %tmp, %a                          store %tmp, %a
  call table_add(%t, %a)                  call table_add__own2(%t, %a)
  call $drop(%tmp)                        store %tmp, null      <- handed over
                                          call $drop(%tmp)      <- nothing left
```

- Where the original copies the parameter for the last time, the owning
  form takes the bytes as they are and clears its own slot of the
  parameter.
- Before every return the owning form drops that slot. On a path that
  kept the value the slot is clear and the drop frees nothing; on a path
  that did not (`if yes { keep(r.copy()) }`), it destroys the value the
  function was given, which is what the caller would have done.
- The caller clears its slot right after the call. Its own drop of the
  slot stays where it was and frees nothing.

No drop is removed, no flag is added and no value changes its place: a
copy is not made and two slots are cleared. Dropping a cleared value of a
quiet type is already what the language does after `take()` (6.8.1), so
the pass relies on no new property of the glue. This form was chosen over
a flag that says who drops, and over an owning form that takes the
argument by reference, because both change what a call looks like, and
because a value a callee reads through its parameter must stay intact
until the callee returns: the caller's slot is cleared after the call,
never during it.

Every parameter of every function is read first, before any call is
changed (a call that already goes to an owning form is no longer a call
that passes a parameter on, so the result would depend on the order of
the functions; it once depended on whether the pass was asked to
report). The pass knows the forms it made by a set, not by their names:
a program may name a function `add__own2`, and then `add` gets no
owning form with that mask.

The owning form is made by lowering the function's HIR again under the
new name (`lower_again_for_keep_move`), then analysing and patching the
result. If the second lowering does not have the copies of the first, the
form is discarded and the callers keep calling the original. An owning
form is not public API and is not given an owning form of its own.

**Nothing moves to the heap.** The value handed over is the same bytes
the copy would have duplicated. A list's buffer and an interface value's
cell were on the heap already; the object itself goes where the copy
would have gone (the list's storage, the field).

## The room of a list

A copy of a list has exactly as much room as it has elements, no
pending `spare()`, and no buffer at all when it is empty. A list that is
handed over is the caller's list and had whatever room the caller's
pushes left it. A program can see room in two ways: a push to a list
while it is walked or lent is allowed when it fits in the list's room
and stops the program when it does not, and a `commit` after a `spare`
that a copy cancelled stops the program. Neither is a memory error, but
a program that stopped in a `--debug` build would have run to the end in
the default build, and the build a program is debugged in must stop
where the build that runs in production stops (#2315).

So where an owning form takes the value (the place of the copy it does
not make), the glue `$adopt` runs on the slot of the value's bytes and
leaves every list in it as its copy would be: `capacity = count` (a
pending spare is a negative capacity, so this cancels it), and an empty
list frees its buffer. It walks what the copy glue walks: the fields of
objects, tuples, optionals, vectors, the payloads of the enum's variant
(into the box of a payload that is the enum itself), the object behind
an interface value (in the value or in its cell) and the elements of
lists. Objects, enums and interface values get one C function each
(`<T>_adopt`, `emit_adopt_value` in `emit_helpers.c`), since a type can
hold itself. It allocates nothing and frees only the buffers of empty
lists: for a list of 2000 rows it writes 2000 words where the copy made
2000 allocations. A type that holds no list gets no glue. Two kinds of
list have no single address for an element, a list kept in columns
(`layout: soa`) and a list of interface values with one buffer for each
implementor: such a list inside a value that is handed over is cloned
and the original freed, which is the copy the program wrote for that
one field.

A function that passes its parameter on adopts nothing: the value is
adopted once, by the function that keeps it.

The next push to an adopted list reallocates, as it would on the copy.
The buffer may be larger than `capacity` says; the runtime never reads
the size of an allocation from the capacity except to copy that many
elements when it grows.

## Where it stops

- **Direct calls only.** The callee must be a function of the module
  with a body.
- **A method called through an interface** is a call of the interface's
  dispatcher. It could be handed over when the method of every
  implementor has an owning form for the parameter, with a second
  dispatcher; that is not done.
- **A function value** is code the caller cannot see: never.
- **A library archive** is called through its stub, which has no body:
  never, and it stays so unless the stub comes to list the owning forms
  the archive exports. The standard library is compiled from source with
  the program, so its copy-to-keep functions do get owning forms.
- **An object passed where its interface is expected**
  (`canvas.add(Circle(2))` with `add(s: Shape)`). The call builds the
  interface value from the object on the way in, so the argument is not
  the caller's slot and is lent. It is the most common reason a call of
  an interface-keeping function does not hand over (51 of 216 such
  calls in the repository's programs). Handing it over needs the
  conversion to be a value the caller owns; today it is built in the
  call expression and, for a large implementor, its cell is not freed
  (#2280), so this waits for that fix.
- **Maps and sets**, for the reason given above.
- **A parameter the function holds for its body** (`param_hold`: a
  value whose copy is only a count going up, such as an object of
  strings and numbers). The function already made its own cheap copy on
  entry; there is nothing to save but a count.
- **Handles.** An object that holds a `shared` handle (the ml layers,
  whose module is a `shared MlModuleOwner` with a `drop` block that
  releases native memory) is not quiet. The move is still right when the
  kept copy cannot be dropped between the copy and the caller's drop of
  the original, because then the object has an owner in both programs
  for the whole window and no `weak` upgrade or `drop` can differ. The
  proof that is missing is that window condition: the callee's code
  after the copy and the caller's code between the call and its drop
  must not drop, replace or clear the place the copy went to. For a
  temporary argument and a callee whose last statement is the push this
  is a local property; it is not implemented.
- **Debug and unoptimized builds** (`--debug`, `--no-optimize`) do not
  run the pass: what the program wrote is what runs.
- **Code size.** One more function per function that has a hand-over
  site and is called with a dead argument (per combination of owned
  parameters in use, in practice one). Functions nobody calls that way
  get none. The C compiler sees the owning form as an ordinary function
  and inlines it by its own rules; the LIR passes run after this one and
  treat it like any other function.

## Looking at what it does

```
IRON_KEEP_MOVE_REPORT=1 ironc build prog.iron     calls handed over, owning forms
IRON_KEEP_MOVE_REPORT=2 ironc build prog.iron     and why each other copy or call stays
IRON_LIR_SKIP=keepmove  ironc build prog.iron     build without the pass
```

```
keep-move: prog.iron:25: copy of `r` in table_add: can hand it over
keep-move: prog.iron:40: copy of `r` in table_add_and_count: stays a copy: the parameter, or something read out of it, is used after the copy or may be referred to
keep-move: owning form table_add__own2
keep-move: prog.iron:76: main hands `r` to table_add
keep-move: prog.iron:83: main lends `r` to table_add: the caller uses the argument after the call, or does not drop it
keep-move: 6 parameters, 6 owning forms, 12 arguments handed over
```

`scripts/keep_move_count.py IRONC FILES...` adds these lines up over a
set of programs: copies of a whole parameter in the standard library and
in the programs, how many can hand over and why the others cannot, and
calls of those functions that hand over.

## Tests

- `test_keep_move` (`tests/integration/keep_move.sh`): seven programs
  whose `.moves` file names every copy and call and what was decided,
  built with the pass, without it, with `--no-optimize` and with
  `--debug`; the same output each time; valgrind on both optimized
  builds; the same C whether the report is asked for or not. Types whose drops print are in them, so the number and order
  of drops is part of the expected output.
- `keep_move_fuzz` (`tests/fuzz/keep_move_fuzz.py`): generated programs
  over quiet types and types that must be left alone (a `drop` block, a
  `copy` block, a `shared` handle to an object with a `drop` block, an
  interface with such an object, an enum or an instance of a generic
  object that holds an object with a `drop` block), about 40 callee
  shapes (16 of them pass the parameter on: a chain, a read before or
  after, one path only, a loop, a `defer`, a function that calls
  itself, two that call each other, the same parameter twice, a
  temporary beside it) and 30 caller shapes (temporary, last use, used
  again, changed after the call, loops, branches, pointers, closures,
  `defer`, fields, elements, the same local twice, a stashed pointer),
  and for an enum a `match` on the parameter or on the caller's local
  with the copy or the call inside an arm. Each program is built with and
  without the pass and must print the same; both run under valgrind.
  Every kept value is changed in place and printed again, so a value
  with two owners shows. Each analysis condition was broken on purpose
  once; the fuzzer catches 11 of the 12 breakages. The twelfth (a value
  stored into a slot that is already reached) guards a lowering shape
  the compiler does not produce today. The fuzzer found the hold's key
  (above) when passing on was added: an interface value passed on
  while held left its lists pinned.

## Prior art

- **Nim** infers `sink` parameters and turns the last use of a local
  into a move ("last read" analysis, destructors RFC). The caller side
  here is that analysis; Iron keeps parameters lent in the language and
  makes the owning form a compiler artefact instead of a signature.
- **Swift** distinguishes `guaranteed` (borrowed) from `owned`
  parameters in SIL and specializes functions by ownership
  (`OwnershipModelEliminator`, function signature optimization). The
  owning form is such a specialization, limited to the copy-to-keep
  shape.
- **Koka and Lean 4 (Perceus)** insert reference count operations
  precisely and reuse a dead value's memory when its count is one. Iron
  values are not counted, so the "unique" fact comes from the static
  last use instead of a run-time count; reuse analysis is what the
  `shared` steps of #2034 would borrow from.
- **Lobster** decides ownership at compile time per call and
  specializes functions by the ownership of their arguments, removing
  most count operations. The mask in `f__own<mask>` is that
  specialization key.
