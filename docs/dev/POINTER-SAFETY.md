# Pointer safety: invariants

What the compiler and the runtime guarantee for checked pointers (`*T`,
`*T`, `?*T`; manual 6.4), and why each part of the implementation
keeps it. `POINTER-LAYOUT.md` and `POINTER-CHECK-ELISION.md` describe the
older header-based checks and the elision pass in more detail; where they
disagree with this file, this file is right.

## The guarantee

1. **No dead storage is read or written through a checked pointer.** Every
   dereference of a pointer whose storage has ended aborts with the message
   of its kind before the storage is touched, in every build mode
   (default, `--release`, `--no-optimize`, `--debug`).
2. **A pointer whose storage is alive never panics.**
3. **The check reads only memory that is never freed**, so it cannot itself
   fault or race with the allocator.

Storage and its end:

| Storage | Ends when |
|---|---|
| a local | it is destroyed: at the end of its block, after the block's defers, in reverse order of declaration |
| a value made in an expression that owns something | it is dropped: at the end of the statement where the call it is given to returns a pointer or a value that holds one (#2125), else after the call. The head of a `for` that reads a list in place, and the subject of a `match`, keep it until the loop or the match is left |
| a `var` captured by a closure (a cell) | the last share of the cell is released |
| a global | never |
| a heap value | `free` |
| an arena value | `reset`, a `restore` to a save point taken before it, the arena's end |
| a shared object | the last strong handle is released |
| a list element borrowed by a call | the call returns |
| the payload of an interface value in a place (a variable, a field, an element of a fixed array) | the place is written, or its storage ends (#2105) |

Data races are outside the guarantee: a program that ends storage on one
thread while another dereferences it is not guaranteed to be caught.

## I1. A pointer's generation alone decides validity

A checked pointer is `{addr, gen}`. `gen` names the storage the pointer was
taken from, and `iron_check_ptr(gen)` answers "is that storage alive" from
runtime tables only. Nothing depends on what produced the pointer (a local
`&`, a field, a list element, a parameter, a call result, a capture), so a
pointer can be copied anywhere without losing its check.

- Stack form (bit 63): `depth | thread number | id`. Live iff the scope
  table of that thread number holds exactly this key (thread number and id)
  at that depth.
- Slot form (bit 62): `arena bit | slot | sequence`. Live iff the
  generation table entry of the slot holds exactly this value.
- `gen == 0` (a null `?*T`) is never live.

## I2. A generation never becomes live again

- A slot's entry changes when its storage ends and the next owner of the
  slot gets the next sequence number; a slot whose sequence is used up is
  retired. Table chunks are never freed.
- A scope key is `(thread number, id)`. Ids of a thread number only grow,
  across the threads that reuse the number. A thread that uses up the 2^35
  ids of its number takes a fresh number and the old one is retired. So no
  key is written to a scope table twice in the life of the process, and
  leaving a scope clears its table entry.
- Arena segments (the allocations between two save points) own a slot each;
  `restore` ends every segment opened since the save point and later
  allocations open new ones.

Consequence: "the table holds this gen" is equivalent to "the storage this
pointer was taken from has not ended".

## I3. An implicit address takes the generation of the storage that holds the place

`emit_place_gen` / `emit_container_gen` (emit_c.c):

| Place | Generation |
|---|---|
| a local | the scope that owns it (I4) |
| a temporary that owns something | one of its own, made with the first pointer into it and ended where it is dropped (`alloca.temp_gen`, #2125) |
| a captured `var` | the cell's (`iron_cell_ptr_gen`), in the declaring frame and in the lambda |
| a global | static (depth 0, always live) |
| a field or inline element of a value | that of the value's own place |
| an element of a bounded vector, or a place inside one (#2848) | the element's own: `iron_bvec_elem_gen(address of the length, slot, index, generation of the vector's place)`, see below. A pointer made for one argument of a call whose callee keeps no pointer, and the generation handed to such a callee for its receiver or a `var` argument, take the generation of the vector's place: the call pins the element (I7) |
| reached through a checked pointer, a heap or arena handle | the pointer's or handle's own gen |
| a field of a shared object | the object's (`iron_rc_ptr_gen`) |
| `self` or a field of it in a pointer-receiver method | the receiver's, handed over by the caller in `iron_self_gen` (the method's own scope when no caller handed one over, which only ends the pointer early); see "The receiver's generation" below |
| a growable list element (call argument only, E0330) | a generation made for the call and ended when it returns; the list is pinned meanwhile. Neither where the callee makes no pointer from the place and can release, replace, grow or reorder no list of such elements (`iron_lir_rows_change_compute`, asked by type; #3648) |
| an element reached through a view, or a place inside one (call argument only, E0330; #2998) | where the function shows that the view is one of a fixed array or a bounded vector in a variable of its own, in `self` or in a field of one (`iron_lir_view_inline_source`): that of the element by the name of the array. For any other view (of a list, a parameter): a generation made for the call and ended when it returns, when the callee may keep the pointer. Nothing is pinned: a view has no list to pin, and a change under the call is E0377 on every build (#2821) |

| the payload of a narrowed `T?` or interface `var` that is assigned again, closure-shared or global (call argument only, E0270) | a generation made for the call and ended when it returns |
| the binding of a type match arm that reads its subject through a view (a `var` parameter, a variable a closure writes, a capture; #2019) | while the view is at the subject: a generation of the view's own, made for the first pointer, ended when the subject is replaced (the value is parked) and when the arm ends (#2024). Once the value was parked: the scope of the arm |

| `self` or a field of it in a method dispatched on a place of interface type (a variable, a field, an element of a fixed array or a bounded vector, a `var` parameter; #2105) | the payload generation of the place: `iron_payload_gen(place, generation of the place)`, see below. A value that only refers to a concrete object (`IRON_IFACE_REF`, a `var` parameter given one) gives the generation of that object (`iron_gen_source`, #2125), and an element of a list lent for the call keeps the call's |

**The receiver's generation (#2125).** `mark_self_and_var_gens`
(lir_optimize.c) decides which methods need the generation of their receiver
and which calls hand it over. A method needs it when it takes the address of
a place in `self`, and when it gives such a place to code that needs the
generation of what it is given: as the receiver of a method that needs one,
called by its name or through an interface, or for a `var` parameter whose
generation the callee reads. The last asks the summaries of the `var`
parameters, which ask in turn which calls hand a receiver's generation over,
so both are computed together to one least fixpoint.

- A receiver behind a handle or a pointer is the object, wherever the handle
  was read from: it takes the generation of the object. An element of a list
  that holds the handle is pinned for the call, and the generation of that pin
  is not used (#3069).
- A concrete object given to a `var` parameter of an interface type is lent by
  a descriptor in the caller's frame. A pointer to the parameter is one to the
  descriptor and ends with the call; a pointer into the object does not. The
  call makes the generation of the descriptor and records the object's as its
  source (`iron_gen_set_source`). A method dispatched on such a descriptor, and
  a pointer into the object made after an `is` test, take
  `iron_gen_source(generation of the descriptor)`. An element of a growable
  list has no source: a pointer into it ends with the call.
- Every method of an Iron library that takes `self` by address is handed the
  generation, because the program does not know which of them use it (one may
  keep the pointer in a global of the library, #2879). In the library's build a
  method with no use for it clears `iron_self_gen` on entry, so that no later
  call reads it.

Tests: `tests/integration/receiver_gen_matrix.py`
(`test_receiver_gen_matrix_one`, `test_receiver_gen_matrix_library`),
`tests/integration/receiver_temporary.iron` and `pointer_in_temporary.iron`
for values made in an expression.

**An element of a bounded vector (#2848).** A bounded vector keeps its
elements inline, in storage that outlives them: `pop()`, `remove(i)` and
`clear()` release an element and leave its slot with the bytes of no
element, and a vector written over the vector may be shorter. With the
generation of the storage a kept pointer read what the element had
released (`val q: *El = gv[1]`, `gv.pop()`, `q.xs.sum()`: reads of the
freed list; the same for a pointer a function or a method returned, or
kept in a field). The runtime keeps one generation per (slot, generation
of the storage the vector is in) in the table of the payload generations,
with the address of the vector's length and the index
(`iron_bvec_elem_gen`, iron_heap_track.c). It is live exactly while the
storage is and the element has kept its slot, the rule of the pin of a
call (I7). It ends:

- where an element leaves its slot, out of the vector or for another slot
  (#3160): `IRON_BVEC_ELEMS_LEFT` on the last slot in `pop()`, on the
  slots from `i` on in `remove(i)` and `insert(i, v)`, on every slot in
  `clear()` and in a `sort` of two elements or more, and
  `IRON_BVEC_ELEMS_REVERSED` in `reverse()`, which leaves the middle one
  of an odd number, written by `emit_bvec_method`. The generations of the
  elements of the vectors kept in those slots end too.
- where the vector is written and the vector now there is too short for
  the slot: `IRON_PLACE_WRITTEN(&target, sizeof target)` follows every
  `STORE`, `SET_FIELD`, `SET_INDEX` and `PTR_STORE` of a value whose bytes
  may include a bounded vector (`iron_lir_store_replaces_emptied`,
  `iron_type_stores_emptied`: the vector itself, an object, a tuple, an
  optional or a fixed array that keeps one, an enum one of whose
  payloads does, an interface value, a type that is not known or not
  looked into: a type parameter, a field of that type). It looks at the generations whose length lies in
  the bytes written and ends those whose length is below index + 1.
- with its owner, as a payload generation does. The owner of an element
  of a vector kept in an element of another is the generation of that
  outer element, so the inner one ends with it.

A write that leaves the elements in their slots leaves the generation, and
the pointer reads the value now there, as one to a variable does: the
element assigned, a place in it written, a vector at least as long
assigned. Until #3160 a `remove` or an `insert` before the element, a
`reverse()` and a `sort` left it too, and the pointer read another element
without a message. An element of an array of fixed size has a generation
of the same kind (the layout is the same), which a `reverse()` and a `sort`
end. The check of a dereference is kept for such a
pointer (`gencheck_place_is_frame_local` says no for an element of a
bounded vector; a `PTR_STORE` of a value that may hold a vector is a
barrier between two checks; `IronLIR_FuncSummary.ends_payload` is set by
the stores above, so a call of a function that makes one is a barrier).

Cost. The lookup takes the lock of the table, so it is made only for a
pointer that can outlive its call. `IronLIR_FuncSummary.keeps_pointer`
says whether a pointer a function is given, or makes into a place it is
given, can be found once it has returned: in its result, in a write
outside its own slots, in a closure or a task, or handed to a function
that is not known. A function of the runtime and a foreign function make
no checked pointer and keep one only when they are given one in a value;
a function of an Iron library has no body in the program either and
counts as one that keeps (`is_library_decl`). For a call of a callee that
keeps none
(`call.keeps_no_pointer`, set by `emit_mark_call_pointers` on the LIR as
it is emitted), the pointer made for an argument (`addr_of.for_call_arg`:
its one use is that call) and the generation of the receiver or of a
`var` argument are those of the vector's place, as before: the pin of the
call (#2483) keeps the element for as long as the call runs. Measured on
`total += peek(gv[i % 3])` in a loop of 200,000 with `--release`:
3,504,138 instructions with main's compiler, 3,504,142 with the fix, and
45,472,627 with the lookup at every call.

A pointer argument made for the call of a callee that may keep it takes
its generation again where the call is written out, after every operand
has run (`_bpg<call>_<argument>`), beside the second check of its index:
a later operand that assigned another vector leaves the callee with the
element now in the slot (#2483), and with that element's generation. (One
that popped the element and pushed another stops the program since #3000:
the element is pinned while the later operands run.)

A pointer made before a call and kept (`val q: *T = v[i]`, then
`show(q)`) is not a place of that call (`iron_lir_addr_made_for_call`:
the address lies in the text of the call). Before, the call checked the
index of `v[i]` again and pinned the element, reading the length of a
vector whose storage could be gone (`val q: *Leg = h.v[1].leg`, `free h`,
`read_leg(q)`: a read of the freed object, valgrind). Such a pointer is
held to its generation alone. The same test decides the generation a
call gives a pointer into the value of a narrowed optional or interface
`var` (the row "call argument only" above): only a pointer made for the
call takes the one made for the call. A kept pointer given to a later
call took it too and read on after the variable was assigned again.

An element of a bounded vector that lies in an element of a growable
list (`rd(xs[i].v[1])`) has the generation of its place, as before: a
pointer into a list element is lent for the call alone (E0330) and the
list is pinned meanwhile, so no pointer to it is kept, and a generation
per element would grow the table with the list.

The address of an element of a fixed array or a bounded vector kept in an
object behind a `heap` or arena handle (`val q: *Part = h.v[1]`) was
written as the address of a copy with a generation read out of the
element, which is not C when the element is an object (`no member named
'gen'`): it is addressed where it lies, with the generation of its place
(`emit_addr_is_inline_element`).

Tests: `tests/integration/bounded_ptr_matrix.py`
(`test_bounded_ptr_matrix`).

**The value of a narrowed place (#2995).** A place of type `T?` that a null
check narrowed, and a place of interface type that an `is` test narrowed,
outlive the value in them. With the generation of the place, a kept
pointer (`val p: *Holder = b.opt`, `val q: *El = self.shape.e`, the result
of a call given one, a pointer kept in an object) read the bytes of no
value after `b.opt = null`, and the bytes of another implementor, or a
freed block, after `self.shape = Other()`. `emit_narrowed_value_gen`
(emit_c.c) gives the pointer a generation of the table:

- an optional: `iron_opt_value_gen(address of its flag, generation of the
  place)`. Live while the storage is and the place has held a value all
  along: an entry like the one of an element of a bounded vector, with the
  flag where that one has the length. It ends after a write that leaves
  the flag clear (`IRON_PLACE_WRITTEN`, which now follows every store of a
  value whose bytes may include an optional as well; `take()` is such a
  store), and with the slot of a bounded vector the place lies in
  (`IRON_BVEC_ELEMS_LEFT`). Another value assigned leaves it, and the
  pointer reads that value.
- an interface value: the payload generation of the place (#2105, below),
  which ends when the place is assigned, whatever the new value is.

The generation of the place is kept where it is right: a slot that is
written once; the binding of a match arm and the variable of a `for`
loop, which keep the value; a place in an element of a growable list,
whose address is lent to one call; a pointer made for a call whose callee
keeps none (`addr_of.for_call_arg`). For an optional the last needs a
callee that also leaves nothing null (`addr_of.value_stays`, from the
summary bits `ends_payload`, `may_free` and `may_spawn`): a call pins the
optional of a receiver and of a `var` argument (#2336) and not that of a
pointer argument, so `peek(self.opt)` whose callee sets the field to null
and then reads its parameter stops at the read. A pointer into a narrowed
local `var` made for a call has the generation of that call, as before.

A store to a local slot no address is taken in is followed by no look at
the table (`alloca.never_addressed`, `emit_mark_addressed_slots`).

The checker does not report the read (#3015 has the same for a bounded
vector). Tests: `tests/integration/narrowed_ptr_matrix.py`
(`test_narrowed_ptr_matrix`).

**The payload of an interface value (#2105).** A place of interface type
outlives the value in it: after `sh = Square(..)` the bytes that were a
`Circle` are a `Square`, or a box that was freed. A pointer a method made
into `self` therefore cannot carry the generation of the place. The
runtime keeps one payload generation per (address of the place,
generation of the storage the place is in), made at the first dispatched
call that hands over a receiver generation and returned by every later one
until it ends (`iron_payload_gen`, iron_heap_track.c). It ends:

- where the place is written: every `STORE`, `SET_FIELD` and `SET_INDEX`
  whose value or target is of a type whose bytes include an interface
  value (`iron_lir_store_replaces_iface`: the interface itself, an object,
  a tuple, an optional, a fixed array or an enum that keeps one, and a
  place of such a type written with a concrete object) is preceded by
  `IRON_PAYLOAD_REPLACED(&target)`, which ends the payload generations of
  the places inside the bytes written. The stores that are not emitted as
  an assignment have it inside: `<I>_store_ref` (a `var` parameter),
  `Iron_SplitList_<I>_set` (an element lent by position, and the last
  element of its implementor's array when it moves into the slot), and the
  inline methods of a bounded vector that move or remove elements
  (`pop`, `remove`, `insert`, `clear`, `reverse`, `sort`). The write of a
  value of the same implementor ends it too: what the old value owned is
  gone, and one rule for every write is simpler to state than two.
  An element lent by position is known by its slot in its implementor's
  array, which is also the address of the first field of the object, so
  its generation is of its own kind, a row (`iron_payload_gen_at`): only
  `_set` ends it (`IRON_PAYLOAD_ROW_REPLACED`), and a method that replaces
  an interface value in that field leaves the pointers made into the
  element as they are (#2316);
- when the owner ends: `iron_gen_end` for a slot generation (a heap or
  arena value, a shared object, a cell, a call's generation, another
  payload generation for an interface value inside a payload), and
  `iron_stack_leave` for a scope. A thread's `payload_depth` bounds the
  depth of its scopes that own a payload generation, so leaving a deeper
  scope costs one comparison; a global's never ends.

So the generation is live exactly while the storage of the place is and
the place still holds the value the pointer was made into, which is I1 and
I2 for this storage. The fast paths read one counter
(`iron_payload_gen_count`): a program that never calls such a method pays
a load and a branch per interface store and per ended generation.

`&` of a temporary or of a place inside one is rejected (E0270). The
variable of a `for` loop belongs to the scope of the iteration.

## I4. Scopes follow destruction order

hir_to_lir opens a scope for every inner block (entered at its start, left
on every exit edge after the block's defers and drops), and one more
after every local whose destruction can run a `drop` block
(`open_scope_after_droppable`): the locals declared after such a local are
left right before it is destroyed. So when a drop block runs, the scopes of
all locals declared after its value are closed and those of the locals
declared before it are open, which is exactly the set of destroyed and
alive locals. `defer` bodies run before any scope of the block is left.

## I5. A scope without a runtime identity cannot be observed

`iron_lir_prune_stack_scopes` removes the markers of a scope when no
pointer to one of its locals can be dereferenced after the scope ended.
A pointer taken in such a scope gets the generation live at function entry
(or the function's own scope). This is sound iff the escape analysis is:
a pointer **escapes** when it, or a value carrying its generation, reaches
anything but a dereference, a comparison or a private local slot:

- a field, element or pointer store, a store to a slot that is not private
  (global, captured, addressed, passed by address), a return, a capture, an
  object or list being built, any instruction not listed as harmless;
- a call argument, unless the callee is a known LIR function whose
  parameter (of type `*T` or `?*T`) does not escape by the same rules
  (least fixpoint over the module), or whose parameter is not a pointer
  (the callee receives the pointee);
- a pointer made from a place reached through it (`p.f`, `p.a[i]`) is
  followed like the pointer itself;
- a pointer-receiver method that takes the address of a field of `self` called on the pointee or
  on a place inside it (the method can keep a pointer with this
  generation anywhere).

For a local of an inner block, a store to any slot and a merge also count
(the slot may outlive the block). For a scope opened in the function's own
body after a droppable local they do not: nothing of the function runs
after that scope ends except destructors, which cannot see a private slot.

## I6. Every dereference is checked, or its check is provably redundant

`lower_genchecks` inserts a `GENCHECK` before every instruction that reads
or writes through a checked pointer or a heap/arena handle: field access,
load, store, a pointer handed to a non-pointer parameter (a method called
through it), and the receiver of a callee that is not a LIR function (an
interface dispatcher, a runtime method). This runs in every build mode.
The methods of collections cannot be called through a pointer (E0220), so
no runtime method receives an unchecked pointer.

The elision pass (off with `--no-optimize` and `--debug`) deletes a check
only when one of these holds:

- **Dominated.** An earlier check of the same root dominates it and no
  instruction between them (on any path, loop back edges included) can end
  storage: `free`, a shared release, an arena operation, a scope leave, an
  allocation, a store that can drop an owning value, a spawn, or a call
  that is not proven free of all of these. A pointer read from a field, a
  list element or a pointer variable is its own root, since what it holds
  can change between two reads.
- **Own frame.** The pointer is the address of `x` taken in this function for a local
  of the function's own scope (or of a scope that ends with it, I5) or a
  global. That storage outlives every instruction of the function.
- **Hoisted.** A check of a loop-invariant root moves to the preheader of
  a loop that is entered and executes the check on every iteration, with
  no storage-ending instruction in the loop.

A deleted check would have passed, so (1) and (2) are unaffected.

A second pass, `src/lir/elide_checks.c`, removes checks for another
reason: the borrow checker has proven the function cannot trip them
(`elide_checks`, manual 6.9.16, `BORROW-CHECK.md` "Dropping run-time
checks"). It runs only in release builds that ask for it, only in fully
verified functions, and only for checks whose rules are all marked
eligible. No rule is, so in every build today this invariant reads as
above. When one is, a check it drops is redundant by the checker's proof,
not by the dominance arguments here, and (1) and (2) hold only as far as
that proof does. The pointer layout does not change either way.

## I7. Storage a call is working on stays valid for the call

- A shared receiver read from a field, a list, a global or a cell is retained
  for the call.
- A receiver reached through a heap or arena handle or a pointer, when the
  callee may free, is pinned: ending its generation during the call panics.
- An interface value other code can reach is pinned while a method
  dispatched on it runs.
  The check is made at every write that can replace it: the write of an
  interface value (`IRON_RECV_PIN_CHECK`), and the write of bytes the
  value lies in, an object, an optional or an array that keeps it, a place
  of interface type written with a concrete object, the elements of a
  bounded vector moved by one of its methods (`IRON_RECV_PIN_CHECK_IN`,
  #2105; before, such a write went unnoticed and the method read the new
  value as its own type).
  An element of a list of interface values lent by position is pinned at
  its slot in its implementor's array, where the first field of the object
  is too. Its pin is of its own kind, a row (`iron_recv_pin_at`), which
  the writes above do not look for: what does is the assignment of the
  element (`IRON_RECV_ROW_CHECK` in `Iron_SplitList_<I>_set` and
  `<I>_assign_row`, which also stops for a method running on an interface
  value kept anywhere in the row) and the read of a `for` round
  (`iron_recv_row_is_pinned`). Before, a method that replaced an interface
  value in the first field of its receiver was stopped as if the element
  had been replaced (#2316).
- The value of an optional place that other code can reach, given by
  address (the receiver of a method that changes it, a `var` argument, or
  a part of the value as one; #2336), is pinned by the address of the
  optional's flag while the call runs, unless the callee leaves no place
  null (`iron_lir_null_change_compute`). The check is made after every
  write that can clear a flag (`IRON_OPT_PIN_CHECK`): a store of a value
  whose bytes hold an optional, and a call of a function without a body
  that is given the address of such bytes. A place left null stops the
  program; a place given another value goes on. The pins are those of
  the thread; a write made by another task is seen after an `await` or a
  `parallel` loop. BORROW-CHECK.md, "The value of an optional place given
  by address".
- An element of a bounded vector that other code can reach, given by
  address (the same operands, and an argument of a `*T` or `?*T`
  parameter; #2483), is pinned in the same table by the address of the
  vector's length and its index (`iron_bvec_pin`), unless the callee
  shortens no vector, and while the later operands of the call run
  (`$hold_elem`, #3000). The same check follows `pop()`, `remove(i)` and
  `clear()` of a bounded vector and every store of a value that holds
  one: a length at or below a pinned index stops the program; an element
  given another value goes on. `pop()`, `remove(j)`, `clear()` and
  `insert(j, v)` ask before they move anything whether an element from `j`
  on is pinned, and stop the program if one is (`IRON_BVEC_SHIFT_CHECK`,
  #3000), also when a task that was started under the pin makes the
  change. `reverse()` and `sort` ask whether an element they move is
  pinned (`IRON_BVEC_REORDER_CHECK`, #3160). The index of a pointer argument is checked
  again when the call is made, and such a call is not inlined. A pointer
  made before the call and kept is not pinned: it has the generation of
  its element (I3, #2848).
  BORROW-CHECK.md, "An element of a bounded vector given by address".
- A list with an element borrowed by a call is pinned: growing past
  capacity, removing, clearing or freeing it panics.
- A `var` parameter takes the caller's place by address. A variable
  outlives the call; for a field or an element the list it is in is
  pinned, the heap, arena or pointed-to value it is in has its generation
  pinned, and the shared object it is in is retained for the call.
- An element of a list of interface values is lent, to a `var` or a pointer
  parameter, by the address of its list and its position (`IronIfaceRow`):
  the callee reads the list each time it uses the element. So besides the
  pin of the list's own buffers (I8), the storage that holds the list is
  kept like that of a field lent by address: the list, heap, arena, pointed-to
  or shared value the list is in (#1575). A receiver is resolved to its
  implementor's array when the method is entered and needs only the list's
  own pin.
- A list element of a concrete type handed to a `var` parameter of an
  interface it implements is used in the list's buffer, and the list is
  pinned like for any element lent by address (#1587).

## I8. List layouts and loops

A `layout: soa` list keeps a column per field in one block. The rules for
element pointers are the same in both layouts, and the fixtures
`ptr_list_aos_*` / `ptr_list_soa_*` run the same programs in each:

- A field passed to a pointer parameter points directly into its column.
  A whole-row loan also accesses those columns in place. Both carry the
  generation of the call's pin, so a retained pointer is stale after the call.
- The pin is on the list's buffer (`items`: the element array or the column
  block). Growth past the capacity, `pop`, `remove`, `insert`, `clear` and
  the free of a pinned list panic in both layouts (the list methods of
  emit_structs.c and of the IRON_LIST_IMPL macros check the pin).
- E0330 rejects the address of an element, or of anything stored inside
  one, anywhere but directly as a call argument, in both layouts.

A `for` loop over a growable list reads its elements through the list
value it took before the first iteration. The body may not change the
list it iterates (E0346 when the body does it directly), and for what the
compiler cannot see the loop pins the buffer like a call that borrows an
element (`$iter_pin` / `$iter_unpin`, the unpin on a scope around the loop
so that every exit runs it). `prune_iter_pins` removes the pin of a loop
whose body has no instruction that could change a list: no free, release,
spawn or await, and no call except to functions whose summary shows
neither (printing is the one runtime call treated as harmless). A
temporary list and a list kept as a stack array need no pin.

A list of interface values is a split list: one array per implementor (or
per field), the shared field arrays and the order index, with no `items`.
Its pin is on `_tracked`, the registry of those buffers, which is allocated
once for every buffer the list can have and so stays where it is while the
list has a buffer (#1562). The loop pin and the pin of an element lent to a
call both use it, and the split list functions of emit_split.c check it:
growing or freeing a buffer the list has (`_iron_sl_realloc_tracked`,
`free`, `realign`), `clear`, `remove`, `pop` and `insert` panic on a pinned
list. A push that takes a first buffer for an implementor the list did not
hold yet moves nothing and is allowed, like a push within the capacity.
Assigning an element (`xs[i] = v`) is allowed as for any list, but one that
changes the element's implementor appends to the new implementor's array
and panics when that array has to grow (the element keeps its position, so
its entry in the order index is written in place and that index never
grows, #2270), so `prune_iter_pins` keeps the pin of a loop whose body
assigns an element of a list of interface values.

The new implementor's array must exist before anyone holds the pin
(#2236). Whoever holds it reads the list through a value of it taken
earlier: the loop's copy, the parameter of a function given the list, the
list operand of `xs[f()]` read before `f` runs. Such a value shares the
order index and every buffer the list had with the list, which is why
nothing a pinned list still allows can hurt it, but a buffer taken
afterwards is null in it. A push is harmless: the readers count the
elements they took. An assignment is not, since the element keeps a
position they reach and its order entry now names the new buffer; the next
read of that position dereferenced null. So where the elements of a list
of the interface can be assigned (the program has such an assignment,
which is also what makes every implementor stored as whole objects), a
list takes a buffer of eight for every implementor when it takes its first
buffer (`Iron_SplitList_<I>__first`, called by the push functions). The
pin exists only once the list has a buffer, so from then on the reader's
value has every array, and an assignment either fits or grows an array
and stops at the pin. The cost is the empty arrays: seven more small
allocations for a list of an interface with eight implementors, and none
for an interface whose elements are never assigned. An interface whose
lists cross a library boundary does it on both sides, since the side that
makes a list does not see the other side's assignments. As a second line,
`Iron_SplitList_<I>_set` checks the pin before it touches the element
when the array it needs is absent. The loop variable
of a large implementor, which points into the array, is a separate matter
(#2218).

Such a value shares the arrays and the order index, but its counts are its
own, and an assignment that changes an implementor changes only the counts
of the list it is written through. A reader that goes by position is right;
one that walks an array up to its count reads the element that left, which
is released, and misses the one that came. `copy()` did (#2970). Where the
elements of the interface can be assigned, `Iron_SplitList_<I>_settle`
takes the elements of a copy from the order index: when the entries are
exactly the first `count` slots of every array the arrays are duplicated
whole, otherwise each element is taken from the slot its entry names (a
push within the capacity before the assignment leaves gaps, so corrected
counts would not be enough). A copy whose glue runs a `copy` block walks
the order index as it was when the copy began and asks
`Iron_SplitList_<I>_keeps` before each element that the list still has it;
if not, the program stops at the pin, whether the list or a second value of
it is copied. `Iron_SplitList_<I>_lent_ranges`, which records for a call
what it reads of the elements (#2876), walks the order index for the same
reason. `tests/integration/iface_list_copy/matrix.py` compares copies with
a model.

A `for` loop over an `[I, unordered]` list walks the arrays by count, one
implementor after another, only where no code of the program assigns, takes
out or lends by address an element of a list of the interface
(`iron_lir_ifaces_changed_by_position`). An unordered list has no positions
under its own name (`E0329`) but may have an `[I]` name too, in either
direction: it is given to an `[I]` parameter, or an `[I]` list is given to
an `[I, unordered]` one. Where some code does change elements by position
(#2286) `hir_to_lir` lowers the module a second time with every such loop
written by position: `$group_order` (`Iron_SplitList_<I>_group_order`) makes
a list of the positions, grouped by implementor as they are when the loop
starts, the loop visits each of them once, and the element at a position is
read, kept in the variable and held for the round as in a loop over an
`[I]` list. The order the loop visits is therefore the same in both forms,
and an element assigned ahead of the loop is visited at its position as the
value it is by then. The cost is one list of `Int` for each such loop; a
program that changes nothing by position has the C it had. An interface
whose lists cross a library boundary counts as changed.
`tests/integration/unordered_loop_by_position/matrix.py` compares each
program with its twin over an `[I]` list.

A method that changes its receiver, called on an element of a list of
interface values (`xs[i].m()`), is given the element in place, as an
element lent to a `var` parameter is, and holds the list for the call
(#1574). It is not run on a copy that is stored back afterwards: the callee
could free the list before the store, and an assignment of the same element
made during the call would be lost. An interface with such a call anywhere
in the program keeps whole elements in its lists (no per-field arrays). An
assignment that changes an element's implementor takes the element out of
its implementor's array and moves that array's last element into the slot,
so `set` checks the receiver pin of both and panics ("an interface value
was replaced while one of its methods is running") when either is the
receiver of a running method.

## I9. A call that can end storage is never taken for one that cannot

The dominated and hoisted cases of I6 and the pins of I7 and I8 ask the
summary of a known callee (`func_summary.c`, `may_free`) whether it can
end storage. The summary is built from the instructions of the function:
an allocation, a free, a release, and every call (a callee without a
summary, such as the drop glue `$drop`, counts as able to). So every
release must be an instruction the summary counts. One was not: the
assignment of an element of a growable list of interface values is a
`SET_INDEX`, and the release of the old element happens inside the list's
`set` (`Iron_SplitList_<I>_set`), which the C emitter calls for it. Such a
`SET_INDEX` counts as able to free (#2082): before, a caller's second
check with only that call between two reads was removed, and the read
was of a shared object the element had held the last handle of
(`ptr_iface_list_set_by_known_function`), or went through a pointer made
from the view of a type match arm on that element (#2024). A new way of
releasing that is emitted only as C needs the same entry.

A store that replaces an interface value ends its payload generations
(I3) also when it releases nothing, the old value owning nothing. The
summary has a bit of its own for it, `ends_payload`, set by the stores
`iron_lir_store_replaces_iface` names and carried to the callers like
`may_free`; the dominated and hoisted cases of I6 treat such a call as one
that can end storage (#2105). The pins of I7 and I8 do not read it.

## The checks as the borrow checker's oracle

Each check here catches a mistake a rule of the borrow checker rules out
(manual 6.9). A build with the borrow audit on (`--borrow-audit`,
`IRON_BORROW_AUDIT=1`, every test build) carries the stamp of each Iron
function, and the panics of these checks then name the function and its
stamp and say when the run reached only verified code: the dangling stack
pointer (B1), the stale heap pointer (B1 or B2), the stale arena pointer and
the stale save point (B1), the double free (B2), the pinned receiver (B1),
the pinned list and the replaced interface value (B3), and the task handle
claimed twice (B2). The checks without a source line (the pins and the
task handle) report the function as unknown. Nothing changes in a run that
passes the checks, nor in a `--release` build. BORROW-CHECK.md, "Run-time
checks as an oracle", describes the table and the test runners that use it.

## Known limits

- 2^30 live slots, 4095 attached threads, 1,048,575 nested scopes: the
  runtime aborts with a message when one is exceeded.
- A drop block that reads a pointer into its own value's fields after
  those fields were destroyed by an inner destructor (a shared field whose
  object's drop block holds a pointer back into the owner) is not caught:
  a value's generation ends after its whole destruction.
- Unchecked pointers (`*unchecked T`, `Box`, `*unchecked Void`) are not covered.
- A loop over a `Map` or a `Set` is not pinned: the body must not add or
  remove entries (manual 9.10).

## Tests

- `tests/fuzz/pf_ptrlife.py`: programs with an exact model of every
  storage's lifetime; run plain, `--opts` (default, `--no-optimize`,
  `--debug` must agree), ASan+UBSan, valgrind and TSan. Fixed seeds run in
  ctest (`prog_fuzz_ptrlife`, `prog_fuzz_ptrlife_opts`).
- `tests/unit/test_runtime_gen_table.c`: I2 for slots, arena segments,
  scopes at any depth, across threads and across thread number reuse and
  exhaustion.
- `tests/lir/test_gencheck_elision.c`: I6.
- `tests/fuzz/pf_ifaceptr.py`: pointers into the payload of an interface
  value, with an exact model of when the place was replaced or ended
  (`prog_fuzz_ifaceptr`, `prog_fuzz_ifaceptr_opts`); the payload tests of
  `test_runtime_gen_table.c`; `tests/integration/iface_payload_pointer`
  (`test_iface_payload_pointer_memcheck`), one program per route of #2105.
- `tests/integration/v4/regressions/ptr_*`, `list_elem_*`, `arena_*`,
  `iface_*`: one fixture per bug.
