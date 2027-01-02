"""A reference model of the thread rule (B7, manual 6.9.8), stated as
happens-before (manual 7.5.2) instead of as the checker's windows (#1211).

A program here is a small tree (`Prog`), not text: the generator of
thread_fuzz.py builds the tree, `render` writes it as Iron, and the two
statements of the rule below read the same tree, so neither depends on a
parser.

1. `races(prog)`: what the rule is for. The program is run once as a set of
   threads; every access to an object or to a captured `var`, and every
   operation that orders threads, is an event. The order between events is
   the happens-before relation of manual 7.5.2 and nothing else:

     - the order of one thread;
     - a `spawn` before everything its task does;
     - everything a task did before the `await` of its handle returns;
     - an atomic store before the load that reads its value (the load of a
       waiting loop that ends on that value);
     - a `send` before the `recv` that takes its value.

   Two accesses to the same place by different threads, one of them a
   write, that are not ordered by that relation and do not both hold the
   same lock, are a data race (7.5.3). The programs branch on nothing a
   thread could change for another (loop counters and constants only), so
   one run has the events of every run. Objects are the real ones of that
   run: there is no notion here of which object a name "may" hold.

   A program the checker accepts must have no race. That direction needs no
   knowledge of how the checker decides, which is why it is the one the
   fuzzer fails on.

2. `verdict(prog)`: what the checker is documented to accept. The same
   question asked with what the checker can know instead of with the real
   run: which object a name holds is known only for local strong handles
   followed by name and for what a local reaches that was built from new
   objects and is only used in place (a private object); an object reached
   any other way may be any object of its type, and only the orderings the manual lists as followed count
   (a sure `await` of a task that leaves nothing running, the atomic and
   channel signals in their one shape, one lock). It answers 'accept' or
   'reject' with the reason. A race-free program the checker rejects that
   this statement accepts, or the reverse, is a difference in precision:
   thread_fuzz.py reports those by class and fails only on a class it does
   not know (KNOWN there).

The fragment: `shared Cell` objects, reached directly, through a copy of
the handle, a field of a `Holder`, a list element, a tuple part, a `weak`
handle made strong again, a `Mutex` (holding the handle, or an object
that holds it), a channel that carries only new objects, or a call;
captured `var`s; tasks
(named and awaited, or not), nested tasks, tasks started by a callee;
`for` loops with bindings declared again on each turn; atomic flags and
channels used as signals, with accesses before and after the signal.

A parallel `for` (#1830): its turns are tasks of one spawn that the loop
joins. They hold the same bindings, so they are compared by what each does
with the objects it reaches (3 of `verdict`), and a turn's own new objects
are its own.

Values that hide state (#1467): a `Counter` holds a `func` field whose
closure writes a `var` it captured, so every copy of the value writes the
same cell with no lock, and its type does not say so. It is used as it is
and inside a `func` value, a list, an optional, a tuple, an enum payload,
a generic object and an interface value, and it crosses by a task's
capture, a task's result, a channel, a lock and a callee that starts a
task. The first half runs the closure's cell as the place it is; the
second states the rule: such a value is not thread-safe, so no task may
name one made outside it, in a lock or out of one, and no channel another
thread uses may carry one.

Globals (#1722): a program may declare globals (`Prog.globals`), each a
`shared Cell`, an `Int` or a `Mutex` that holds a `shared Cell`, used by
name, by a method, under a guard, or through a function that uses it
(itself or through one more function). They are declared one by one or by
destructuring (`val (a, b) = (shared Cell(0), 1)`, `Prog.split`): a name
of a destructuring is a global like any other, so the run, the races and
the documented verdict are the same in both declarations, and so must the
checker's answer be. For the run a global is the object it holds, declared
before everything else (`model_view`); the documented rule for a global
that is no lock is the one of `E0380` (`_global_verdict`).

Places in an object (#2168): an access of a `Cell` may be written one
step further in than `h.v`, or as something other than an assignment
(PLACES): a field of an object the cell holds by value, an element of a
list it holds, either of them or `h.v` itself given to a `var` parameter,
a method called on the part, by value or named through its type, and a
method that changes the list. Each writes or reads the cell that `h.v = 7`
and `eat(h.v)` do, so the run, the races and the documented verdict are
those of the program with the plain access (only the signal of 6.9.8 asks
for `h.f` itself). The statement carries the writing as a fifth item.

Every program has a second writing (`Prog.handles`), in which each lock,
channel and flag is made behind a `shared` handle and tasks capture the
handle. A handle to a synchronization object is that object under one more
name, so both statements of the rule read the tree as before and must give
the answers they give for the first writing (#1405).
"""

import os
import random
import re

PRELUDE = '''import atomic

object Cell {
    var v: Int
    init(v: Int) {
        self.v = v
    }
    func bump() {
        self.v += 1
    }
    readonly func peek() -> Int {
        return self.v
    }
}

object Holder {
    val c: shared Cell
    init(c: shared Cell) {
        self.c = c
    }
    func bump() {
        self.c.v += 1
    }
}

func eat(n: Int) {
}
'''

# The `takes` writing (#1473): a Cell also keeps an optional value that is
# never copied implicitly, and a direct write of the cell is the take of
# it (`eat_tag(c.tag.take())`), which leaves null there. A take of an
# optional place is a write of the place, so the run, its races and the
# documented verdict are those of the program that assigns `c.v`.
TAKES_PRELUDE = PRELUDE.replace('''object Cell {
    var v: Int
    init(v: Int) {
        self.v = v
    }
''', '''object Tag {
    var marks: [Int]
    init() {
        self.marks = [1]
    }
}

func eat_tag(t: Tag?) {
}

object Cell {
    var v: Int
    var tag: Tag?
    init(v: Int) {
        self.v = v
        self.tag = Tag()
    }
''')
assert TAKES_PRELUDE != PRELUDE

# What a program with a place of #2168 declares instead of `Cell`: the
# same object with a part it holds by value and a list.
PLACES_CELL = '''object Inner {
    var v: Int
    init() {
        self.v = 0
    }
    func bump() {
        self.v += 1
    }
}

object Cell {
    var v: Int
    var inner: Inner
    var items: [Int]
    init(v: Int) {
        self.v = v
        self.inner = Inner()
        self.items = [1, 2]
    }
    func bump() {
        self.v += 1
    }
    readonly func peek() -> Int {
        return self.v
    }
}

func set7(var n: Int) {
    n = 7
}

func raise_inner(var part: Inner) {
    part.v += 1
}
'''

# how a place in a cell is written and read through the handle `{x}`
PLACES = {
    'arg': ('set7({x}.v)', 'eat({x}.v)'),
    'deep': ('{x}.inner.v = 7', 'eat({x}.inner.v)'),
    'item': ('{x}.items[0] = 7', 'eat({x}.items[0])'),
    'deeparg': ('set7({x}.inner.v)', 'eat({x}.inner.v)'),
    'itemarg': ('set7({x}.items[0])', 'eat({x}.items[0])'),
    'part': ('{x}.inner.bump()', 'eat({x}.inner.v)'),
    'static': ('Inner.bump({x}.inner)', 'eat({x}.inner.v)'),
    'vararg': ('raise_inner({x}.inner)', 'eat({x}.inner.v)'),
    'push': ('{x}.items.push(3)', 'eat({x}.items[0])'),
}
# the handle of each form that has such writings
PLACE_HANDLES = {'direct': '{n}', 'method': '{n}', 'field': '{n}.c', 'fmethod': '{n}.c',
                 'elem': '{n}[0]'}
# the writings that are `h.f` on the handle, as the signal of 6.9.8 asks
PLAIN_PLACES = (None, 'arg')


def place_of(s):
    """The writing of #2168 an access statement carries, or None."""
    return s[4] if len(s) > 4 else None


HELPERS = {
    'sum_ints': """func sum_ints(xs: [Int]) -> Int {
    var total = 0
    for x in xs {
        total += x
    }
    return total
}
""",
    'poke': """func poke(v: ViewMut[Int], k: Int, n: Int) {
    v[k] = n
}
""",
    'board': """object Board {
    var xs: [Int]
    init() {
        self.xs = [0, 0]
    }
}
""",
    'slots': """object Slots {
    var xs: [Int]
    init() {
        self.xs = [0, 0]
    }
}
""",
    'peek': """object Peek {
    val src: *Slots
    init(s: *Slots) {
        self.src = s
    }
}
""",
    'parcel': 'object Parcel { val c: shared Cell }\n',
    'global_read': """var global_cell = Cell(0)

//iron:noborrow
func write_global_cell() {
    val p = Ptr.cast[Cell](Ptr.of(global_cell))
    p.v = 7
}
""",
    'run_fn': '''func run_fn(f: func() -> Void) {
    f()
}
''',
    'fn_hold': '''object FnHold {
    val f: func() -> Void
}
''',
    'safe_hold': '''object SafeHold {
    val f: threadsafe func() -> Void
}
''',
    'run_safe': '''func run_safe(f: threadsafe func() -> Void) {
    f()
}
''',
    'give_fn': '''func give_fn(fs: [func() -> Void]) -> func() -> Void {
    return fs[0]
}
''',
    'touch': '''func touch(c: shared Cell) {
    c.v = c.v + 1
}
''',
    # a function that only reads through its parameter, itself and through
    # the function it hands it to (#1318)
    'look': '''func glance(c: shared Cell) -> Int {
    return c.v
}

func call_sink(f: func(Int) -> Void, n: Int) {
    f(n)
}

func look(c: shared Cell) {
    call_sink(eat, c.v + glance(c))
}
''',
    'detach': '''func detach(c: shared Cell) {
    spawn("detached") {
        c.v = 3
        return 0
    }
}
''',
    'locked': '''func locked(m: Mutex[shared Cell]) {
    val g = m.lock()
    val q: shared Cell = g.get()
    q.v = q.v + 1
}
''',
    'drain': '''func drain(ch: Channel[shared Cell]) {
    spawn("drainer") {
        val c: shared Cell = ch.recv()
        c.v = 9
        return 0
    }
}
''',
    'work': '''interface Work {
    func run()
}

object Job impl Work {
    val c: shared Cell
    init(c: shared Cell) {
        self.c = c
    }
    func run() {
        self.c.v += 1
    }
}
''',
    # a value that hides state: every copy of a `Counter` runs the same
    # closure over the same `var` (#1467)
    'counter': '''object Counter {
    val bump: func() -> Int
}

func make_counter() -> Counter {
    var n = 0
    return Counter(func() -> Int {
        n = n + 1
        return n
    })
}

object Wrap[T] {
    val item: T
}

object Vault[T] {
    val m: Mutex[T]
}

enum Slot {
    Empty,
    Full(Counter),
}

interface Ticker {
    readonly func tick() -> Int
}

object ByCounter impl Ticker {
    val c: Counter
    readonly func tick() -> Int {
        return self.c.bump()
    }
}

func first_of(p: (Counter, Int)) -> Int {
    val (a, k) = p
    return a.bump() + k
}

func as_optional(c: Counter) -> Counter? {
    return c
}

func use_optional(x: Counter?) -> Int {
    if x != null {
        return x.bump()
    }
    return 0
}

func poke(s: Slot) -> Int {
    match s {
        Slot.Full(c) -> {
            return c.bump()
        }
        Slot.Empty -> {
            return 0
        }
    }
    return 0
}

func as_ticker(c: Counter) -> Ticker {
    return ByCounter(c)
}
''',
    # (after `counter` in the order the helpers are written)
    'kglobal': '''val kglobal = make_counter()

func kglobal_hit() -> Int {
    return kglobal.bump()
}
''',
    'kdetach': '''func kdetach(c: Counter) {
    spawn("detached") {
        c.bump()
        return 0
    }
}
''',
    # a `var` object a task captures (#1829): written through a method,
    # a method of a part, the method named through the type, a `var`
    # parameter or a field, and read through `readonly` methods, a field or
    # a parameter. `level` has no tier in the interface and is `readonly`
    # in its one implementation: a call of it changes nothing
    'tally': '''object Part {
    var k: Int
    init() {
        self.k = 0
    }
    func bump() {
        self.k += 1
    }
    readonly func peek() -> Int {
        return self.k
    }
}

interface Meter {
    func tick()
    func level() -> Int
}

object Tally impl Meter {
    var n: Int
    var part: Part
    init() {
        self.n = 0
        self.part = Part()
    }
    func bump() {
        self.n += 1
    }
    readonly func peek() -> Int {
        return self.n
    }
    func tick() {
        self.n += 1
    }
    readonly func level() -> Int {
        return self.n
    }
}

func tally_raise(var t: Tally) {
    t.n += 1
}

func tally_look(t: Tally) -> Int {
    return t.n
}
''',
    'slip': '''func slip(m: Mutex[shared Cell]) {
    val q: shared Cell = m.lock().get()
    q.v = q.v + 1
}
''',
}

# ------------------------------------------------------------------ tree
#
# A statement is a tuple; the first item is its kind.
#
#   ('decl', how, name, of)   how: new | alias | holder | vholder | list |
#                             tuple | weak | var | flag | chan | mutex |
#                             mutexof | mutexh | rwlock | hchan ; `of` is
#                             the name it is made from
#   ('acc', form, name, rw, place)   the same access of a form of
#                             PLACE_HANDLES, written as PLACES[place] (#2168)
#   ('acc', form, name, rw)   form: direct | method | field | fmethod |
#                             hmethod | take | elem | tuple | weak | guard |
#                             gheld | relock | touch | locked | slip | detach | var |
#                             rguard | wguard | recvh | vlam ; rw: 'r' or 'w'
#                             (`vlam`: a `var` used by a closure made there
#                             and given to a function that calls it, #1830)
#   ('spawn', handle, body)   handle: a name, or None for a task nobody can
#                             await
#   ('await', handle)
#   ('set', flag)  ('wait', flag, style)   style: while | break
#   ('send', chan) ('recv', chan)
#   ('sendh', chan, name)     a handle sent on a `Channel[shared Cell]`; the
#                             `recvh` access takes one and writes through it
#   ('sendn', chan)           a new object made in the send
#                             (`ch.send(shared Cell(0))`): nothing of the
#                             sender names it, so the send is an access of
#                             nothing (#1408, #1505)
#   ('sendn', chan, read)     the same, made from a field the sender reads
#                             (`ch.send(shared Cell(c.v))`): `read` is an
#                             ('acc', 'direct', name, 'r') made before the send
#   ('loop', body)            `for i in range(2)`
#   ('if0', body)             `if i == 0`, in a loop
#   ('continue',)

#
# Values that hide state (#1467); `<w>` is a key of KW, the way the
# `Counter` is held:
#   ('decl', 'counter', name, None)       `val name = make_counter()`
#   ('decl', 'kw:<w>', name, counter)     the counter inside a value
#   ('decl', 'cmutex:<w>', name, counter) a lock that holds such a value
#   ('decl', 'cchan:<w>', name, None)     a channel of such values
#   ('acc', 'k:<w>', name, 'w')           the closure is called
#   ('acc', 'kguard:<w>', lock, 'w')      called under a guard of the lock
#   ('acc', 'krecv:<w>', chan, 'w')       one is received, and called
#   ('acc', 'kdetach', counter, 'w')      a callee starts a task that calls it
#   ('decl', 'crwlock:<w>', name, counter) an `RWLock` that holds such a value
#   ('acc', 'krguard:<w>', lock, 'w')     called under a read guard of it
#   ('decl', 'cvault:<w>', name, counter) a `shared` object with a `Mutex`
#                                         field that holds one (#1419)
#   ('acc', 'kvault:<w>', vault, 'w')     called under a guard of that field
#   ('acc', 'kglobal', None, 'w')         a function calls the one a global holds
#   ('pfor', body)                        `for q in range(2) parallel`: two
#                                         turns on two threads, joined by
#                                         the loop. Its body holds accesses
#                                         of these, or (#1830) what a task's
#                                         body holds
#   ('pfor', body, list, name)            `for name in list parallel`, over a
#                                         ('decl', 'pair', list, cell): each
#                                         turn's `name` is the same cell
#   ('turnlock', lock, guard)             the first statement of a ('pfor')
#                                         body: `val guard = lock.lock()`,
#                                         held to the end of the turn, so the
#                                         turns run one at a time (#1830)
#   ('slots', name, 'list')               `var name: [Int] = [0, 0]`: a list
#                                         whose element `name[q]` is the own
#                                         element of a turn of a ('pfor')
#                                         over a range (#2215)
#   ('slots', name, 'board')              `val name = shared Board()`: an
#                                         object that holds such a list
#   ('slots', name, 'again', board)       `val name = board`: a second
#                                         binding of the object
#   with `--pointers` (#2329):
#   ('slots', name, 'shelf')              `var name = Slots()`: an object
#                                         that holds such a list
#   ('slots', name, 'ptr', shelf)         `val name: *Slots = shelf`: a
#                                         checked pointer to the object
#   ('slots', name, 'hold', shelf)        `val name = Peek(shelf)`: an
#                                         object with the pointer in a field
#   ('slots', name, 'grid')               `var name: [[Int]] = [[0, 0],
#                                         [0, 0]]`; its rows are the lists
#                                         `name.0` and `name.1` of an
#                                         ('elem') (`name[0]`, `name[1]`)
#   ('each', body, grid, name)            `for name in grid`: `name` is one
#                                         row of the grid in place, a list
#                                         of an ('elem') in the body
#   ('elem', name, form)                  in the body of a ('pfor') over a
#                                         range; form: own (`name[q] =
#                                         name[q] + 1`, the write) | ownr
#                                         (`eat(name[q])`) | len | const
#                                         (`eat(name[0])`) | calc
#                                         (`eat(name[1 - q])`) | call (the
#                                         list given to a function that
#                                         reads it) | iter (a loop over it)
#                                         | with `--views` (#2323): vconst
#                                         (`name.view_mut()[0] = q`) | vbind
#                                         (the view bound to a `val` of the
#                                         turn, then `v[0] = q`) | vcall
#                                         (`poke(name.view_mut(), 0, q)`) |
#                                         vown (`name.view_mut()[q] = q`) |
#                                         vread (`eat(name.view_mut()[q])`)
#                                         | spare (`name.spare(1)[0] = q`
#                                         and `name.commit(1)`) | rview
#                                         (`eat(name.view()[q])`)
#   ('sendk', chan, counter, <w>)        the value is made in the send
#   ('spawnr', handle, body, name)        a task whose result is `name`
#   ('awaitr', handle, name)              `val name = await handle`
#
# Globals (#1722); the global's kind is in `Prog.globals`:
#   ('acc', 'g:direct', global, rw)       a cell global: `g.v = 7`, `eat(g.v)`
#   ('acc', 'g:method', global, rw)       `g.bump()`, `eat(g.peek())`
#   ('acc', 'g:fn', global, rw)           through a function: `g_set()`, `eat(g_get())`
#   ('acc', 'g:fn2', global, rw)          through a function that calls that one
#   ('acc', 'g:arg', global, 'w')         a function gives the handle the global
#                                         holds to one that writes through it:
#                                         `g_hand()`, which calls `touch(g)`.
#                                         A task that does it writes the
#                                         global (#3664); only the stored
#                                         cases have it
#   ('acc', 'g:drop', global, rw)         a value whose `drop` block does it ends
#                                         where the statement is (#1755)
#   ('acc', 'g:copy', global, rw)         a value whose `copy` block does it is
#                                         copied there
#   ('acc', 'g:init', global, rw)         a value whose `init` does it is made
#   ('acc', 'g:dropfn', global, rw)       a function ends a value whose `drop`
#                                         block does it
#   ('acc', 'g:late', global, rw)         a function gives a function that does
#                                         it, declared after it, to one that
#                                         calls what it is given (#1756)
#   ('acc', 'g:val', global, rw)          a function that does it, held by a
#                                         `val` and called by that name (#1763)
#   ('acc', 'g:alias', global, rw)        the same through a second `val`
#   ('acc', 'g:valarg', global, rw)       the `val` is given to a function that
#                                         calls what it is given
#   ('acc', 'g:namearg', global, rw)      the function is given by name
#   ('acc', 'g:lam', global, rw)          a `val` holds a lambda that calls the
#                                         function, and is called
#   ('acc', 'g:lamarg', global, rw)       that `val` is given to a function that
#                                         calls what it is given
#   ('acc', 'g:outer', global, rw)        the `val` is declared at the start of
#                                         `main` and holds the function
#   ('acc', 'g:outerlam', global, rw)     the same, holding a lambda
#   ('acc', 'g:ulist', global, rw)        a function that does it, held where
#                                         the code that runs it cannot see
#                                         which function it is (#1763): an
#                                         element of a list of functions
#                                         made at the start of `main`
#   ('acc', 'g:ufield', global, rw)       a field of an object made there
#   ('acc', 'g:uglobal', global, rw)      a global that holds the function
#   ('acc', 'g:uresult', global, rw)      the result of a call given the list
#   ('acc', 'g:uvar', global, rw)         a `var` given the element
#   ('acc', 'g:uarg', global, rw)         the element is given to a function
#                                         that calls what it is given
#   ('acc', 'g:ucallee', global, rw)      a function calls the global that
#                                         holds the function
#   ('acc', 'g:ulam', global, rw)         a lambda calls its parameter, and is
#                                         given the element
#   ('acc', 'g:tsfield', global, 'w')     a lock global: the function that
#                                         writes under its guard, called as a
#                                         field declared `threadsafe func`
#   ('acc', 'g:pfield', global, 'w')      the same in a field of plain `func`
#   ('acc', 'g:tscell', global, rw)       a cell global: the function that
#                                         does it, with no lock, made a
#                                         `threadsafe func` (#2175) as an
#                                         element of a list of them made at
#                                         the start of `main`, and called
#                                         there
#   ('acc', 'g:tshold', global, rw)       as a field of an object made there
#   ('acc', 'g:tsglobal', global, rw)     as a global declared `threadsafe
#                                         func`
#   ('acc', 'g:tsarg', global, rw)        given by name to a function that
#                                         takes a `threadsafe func` and calls
#                                         it
#   ('acc', 'g:tslam', global, rw)        a lambda that calls it is given
#   ('acc', 'g:tsval', global, rw)        a `val` declared `threadsafe func`
#                                         holds it and is called
#   ('acc', 'g:tsplain', global, rw)      a `val` of no declared type holds
#                                         it and is given
#   ('acc', 'g:int', global, 'r')         an `Int` global: `eat(g)`
#   ('acc', 'g:intfn', global, 'r')       `eat(g_get())`
#   ('acc', 'g:guard', global, rw)        a lock global, under its guard
#   ('acc', 'g:lockfn', global, 'w')      a function writes under its guard
#   ('gstore', global, name)              `g.lock().set(name)`: the lock global
#                                         holds the object `name` from here on

#
# Globals the turns of a parallel `for` use through functions (#2325); the
# global's kind is in `Prog.turn_globals`, `tvar` (`var tv1 = 0`), `tcell`
# (`val tc1 = shared Cell(0)`), `tlist` (`var tx1: [Int] = [0, 0]`), `tbook`
# (`var tb1 = TBook()`, an object that holds a `Map`) or `tlock`
# (`val tm1 = Mutex(0)`, which holds nothing: functions take it around
# their use of the `tvar` of `Prog.turn_lock`):
#   ('tg', 'fn', global, rw)              a function does it: `tv1_bump()`,
#                                         `eat(tv1_read())`
#   ('tg', 'fn2', global, rw)             a function that calls that one
#   ('tg', 'val', global, rw)             the function, held by a `val` of
#                                         the turn and called by that name
#   ('tg', 'arg', global, rw)             the function, given by name to one
#                                         that calls what it is given
#   ('tg', 'drop', global, rw)            a value whose `drop` block does it
#                                         ends there
#   ('tg', 'name', global, rw)            by name: `tv1 = tv1 + 1`, `eat(tv1)`
#   ('tg', 'locked', global, 'w')         a function writes it under the lock
#   ('tg', 'lockhere', global, rw)        the statement takes the lock and
#                                         calls the function that does it
#   ('tg', 'cfn', global, rw)             a cell global: `tc1_set()`,
#                                         `eat(tc1_get())`
#   ('tg', 'own', global, 'w')            a list global: `tx1[q] = tx1[q] + 1`,
#                                         the turn's own element
#   ('tg', 'ownfn', global, 'w')          the same in a function given `q`
#   ('tg', 'first', global, 'r')          a function reads element 0
#   ('tg', 'len', global, 'r')            a function reads the length
#   ('tg', 'put', global, 'w')            a function writes element 0
#   ('tg', 'sort', global, 'w')           a function sorts the list in place
#   ('tg', 'bput', global, 'w')           a book global: a function calls the
#                                         method that puts an entry in its
#                                         map (#2435)
#   ('tg', 'bsize', global, 'r')          a function reads the map's length
#   ('tg', 'fill', global, 'w')           a list global: a function has the
#                                         loop whose turns write their own
#                                         elements (#3284)
#   ('tg', 'beside', global, 'w')         a function is lent the list, starts
#                                         a task that reads it as its
#                                         parameter, and has that loop
#   ('tg', 'sum', global, 'r')            a function is lent the list and
#                                         reads all of it
#   ('tg', 'at', global, 'r')             by name: `eat(tx1[0])`

WRITE_ONLY = {'hmethod', 'touch', 'locked', 'slip', 'detach'}

# how a Counter is held: the type, the value made from the counter `{c}`,
# and a call of its closure through `{x}`
KW = {
    'obj': ('Counter', '{c}', '{x}.bump()'),
    'func': ('func() -> Int', '{c}.bump', '{x}()'),
    'list': ('[Counter]', '[{c}]', '{x}[0].bump()'),
    'optional': ('Counter?', 'as_optional({c})', 'use_optional({x})'),
    'tuple': ('(Counter, Int)', '({c}, 1)', 'first_of({x})'),
    'enum': ('Slot', 'Slot.Full({c})', 'poke({x})'),
    'generic': ('Wrap[Counter]', 'Wrap[Counter]({c})', '{x}.item.bump()'),
    'interface': ('Ticker', 'as_ticker({c})', '{x}.tick()'),
}


def hides(word):
    """Is this declaration or access form one of a value that hides state?"""
    return word in ('counter', 'kdetach', 'kglobal') or word.split(':')[0] in (
        'kw', 'cmutex', 'cchan', 'k', 'kguard', 'krecv', 'crwlock', 'krguard', 'cvault', 'kvault')


class Prog:
    """`handles`: every lock, channel and flag of the program is made
    behind a `shared` handle (`shared Mutex(...)`), and a function given
    one takes the handle. The handle is the object under one more name, so
    nothing else changes: the run, its races and the documented verdict are
    those of the program without handles (#1405)."""

    def __init__(self, body, note='', handles=False, globals=None, split=True, deep=False):
        self.body = body
        self.note = note
        self.handles = handles
        # `deep` (#1622): a value whose block uses a global is written
        # DEEP lists down, and a use of a global by name also ends a list
        # as deep of an object with no block. What a value runs is read
        # from its type however deep it is nested, and a type that names
        # no block runs none: the run, its races and the documented verdict
        # are those of the program without it.
        self.deep = deep
        # The globals, in the groups they are declared in: [[(name, kind)]],
        # kind `cell`, `int` or `lock`. With `split` a group of several is
        # one destructuring declaration; without, each has its own.
        self.globals = globals or []
        self.split = split
        # `--turns` (#2325): [(name, kind)], and lock -> the `tvar` whose
        # functions take it.
        self.turn_globals = []
        self.turn_lock = {}
        # `--renamed` (#3788): cell global -> how the function that writes
        # it names it, one of TURN_ROUTES.
        self.turn_routes = {}

    def like(self, body=None, **changes):
        """This program with another body, or other settings."""
        p = Prog(self.body if body is None else body, self.note, self.handles, self.globals,
                 self.split, self.deep)
        p.turn_globals = self.turn_globals
        p.turn_routes = self.turn_routes
        p.turn_lock = self.turn_lock
        for k, v in changes.items():
            setattr(p, k, v)
        if hasattr(self, 'tags'):
            p.tags = self.tags
        if getattr(self, 'takes', False) and 'takes' not in changes:
            p.takes = True
        return p

    def global_kinds(self):
        return {name: kind for group in self.globals for name, kind in group}


# A captured `var` that holds an object (#1829): how it is written and how
# it is read. Each is the access of the cell that `name = name + 1` and
# `eat(name)` are for a `var` that holds an `Int`. The last is the one form
# of a `var` of interface type (`viface`).
OBJECT_FORMS = {
    'vo:method': ('{n}.bump()', 'eat({n}.peek())'),
    'vo:field': ('{n}.n = {n}.n + 1', 'eat({n}.n)'),
    'vo:static': ('Tally.bump({n})', 'eat(Tally.peek({n}))'),
    'vo:part': ('{n}.part.bump()', 'eat({n}.part.peek())'),
    'vo:arg': ('tally_raise({n})', 'eat(tally_look({n}))'),
    'vo:iface': ('{n}.tick()', 'eat({n}.level())'),
}
VAR_DECLS = ('var', 'vobj', 'viface')


# `--lent` (#2410): a `var` that holds an object holds a list or a map of
# one entry instead, and the object is reached as what `get` lends of it:
# `name.get(0)` of a map or a list, `name.get_unchecked(0)` of a list. The
# object has a part that is never copied, so the collection lends it where
# it is kept, and a method that changes it changes the collection: each
# access is the access of the `var` it was. A write that has no form on a
# lent value (a field assignment is E0389, a `var` argument needs a place,
# a method of a part that shares nothing is E0235) is the method call.
LENT_FORMS = {
    'vo:method': ('{x}.bump()', 'eat({x}.peek())'),
    'vo:field': ('{x}.bump()', 'eat({x}.n)'),
    'vo:static': ('Tally.bump({x})', 'eat(Tally.peek({x}))'),
    'vo:part': ('{x}.tick()', 'eat({x}.part.peek())'),
    'vo:arg': ('{x}.bump()', 'eat(tally_look({x}))'),
    'vo:iface': ('{x}.tick()', 'eat({x}.level())'),
}
LENT_KINDS = ('map', 'list', 'unchecked')


def lent():
    return os.environ.get('THREAD_FUZZ_LENT') == '1'


# Set by render(): the program starts a task that the block which starts
# it does not await. A list such a task captures is E0328 whatever the
# task does with it, so every `var` of the program is a map.
_LENT_MAPS_ONLY = [False]


def _awaited_where_started(stmts):
    for i, s in enumerate(stmts):
        if s[0] in ('spawn', 'spawnr'):
            at = next((k for k in range(i + 1, len(stmts))
                       if stmts[k][0] == 'await' and stmts[k][1] == s[1]), None)
            # a `continue` on the way leaves the turn before the await
            if at is None or any(t[0] == 'continue' for t in _walk(stmts[i + 1:at])):
                return False
            if not _awaited_where_started(s[2]):
                return False
        elif s[0] in ('loop', 'if0', 'pfor') and not _awaited_where_started(s[1]):
            return False
    return True


def lent_kind(name):
    """How the `var` `name` holds its object in the `--lent` writing: by its
    name, so that the declaration and every access agree and nothing is
    drawn."""
    if _LENT_MAPS_ONLY[0]:
        return 'map'
    return LENT_KINDS[sum(ord(ch) for ch in name) % len(LENT_KINDS)]


def lent_value(name):
    return f'{name}.get_unchecked(0)' if lent_kind(name) == 'unchecked' else f'{name}.get(0)'


def lent_global(name):
    """What `get` lends of the `tvar` global `name` in the `--lent` writing:
    the global holds a list of one object."""
    return f'{name}.get(0)' if sum(ord(ch) for ch in name) % 2 else f'{name}.get_unchecked(0)'


def _lent_decl(name, ty):
    if lent_kind(name) == 'map':
        return f'var {name} = {ty.lower()}_map()'
    return f'var {name}: [{ty}] = [Tally()]'


def is_var_form(form):
    return form in ('var', 'vlam') or form in OBJECT_FORMS


# A cell global used through a function value (#1763).
VALUE_FORMS = ('val', 'alias', 'valarg', 'namearg', 'lam', 'lamarg', 'outer', 'outerlam')

# A cell global used through a function value that the code which runs it
# cannot follow (#1763), and a lock global written under its guard by a
# function held in a field: a `threadsafe func` (`tsfield`, which a task
# may call) or a plain `func` (`pfield`, which it may not).
# A cell global used through a `threadsafe func` (#2175): the function is
# held to what a task is where the value is made, whoever runs it.
PROMISED_FORMS = ('tscell', 'tshold', 'tsglobal', 'tsarg', 'tslam', 'tsval', 'tsplain')
# the forms whose value is made at the start of `main`
_PROMISED_HELD = ('tscell', 'tshold')
UNFOLLOWED_FORMS = ('ulist', 'ufield', 'uglobal', 'uresult', 'uvar', 'uarg', 'ucallee', 'ulam')
LOCK_VALUE_FORMS = ('tsfield', 'pfield')
# the forms that read the list made at the start of `main`
_ULIST_USERS = ('ulist', 'uresult', 'uvar', 'uarg', 'ulam')


# More levels than any walk of a type once stopped at (16, #1622).
DEEP = 18


def _deep(value):
    return '[' * DEEP + value + ']' * DEEP


def _acc_lines(form, name, rw, uid, deep=False, takes=False, place=None):
    w = rw == 'w'
    if takes and w and form in ('direct', 'g:direct', 'field', 'elem'):
        place = {'direct': f'{name}.tag', 'g:direct': f'{name}.tag', 'field': f'{name}.c.tag',
                 'elem': f'{name}[0].tag'}[form]
        return [f'eat_tag({place}.take())']
    if place and not takes:
        write, read = PLACES[place]
        return [(write if w else read).format(x=PLACE_HANDLES[form].format(n=name))]
    if form in OBJECT_FORMS and lent():
        write, read = LENT_FORMS[form]
        return [(write if w else read).format(x=lent_value(name))]
    if form in OBJECT_FORMS:
        write, read = OBJECT_FORMS[form]
        return [(write if w else read).format(n=name)]
    if form == 'kdetach':
        return [f'kdetach({name})']
    if form == 'kglobal':
        return ['eat(kglobal_hit())']
    if form.startswith('g:'):
        how = form[2:]
        if how == 'direct':
            use = [f'{name}.v = 7'] if w else [f'eat({name}.v)']
            if deep:
                # a near miss: a value as deep that runs no block
                use += ['{', f'    val plain{uid} = {_deep("Plain(1)")}',
                        f'    eat(plain{uid}.len())', '}']
            return use
        if how == 'method':
            return [f'{name}.bump()'] if w else [f'eat({name}.peek())']
        if how in ('fn', 'fn2'):
            tail = '2' if how == 'fn2' else ''
            return [f'{name}_set{tail}()'] if w else [f'eat({name}_get{tail}())']
        if how == 'arg':
            return [f'{name}_hand()']
        if how in ('drop', 'copy', 'init'):
            ty = f'{how.capitalize()}{rw.upper()}{name}'
            a, b = f'made{uid}', f'copy{uid}'
            if how == 'init':
                return [f'eat({ty}().k)']
            if how == 'drop':
                if deep:
                    return ['{', f'    val {a} = {_deep(ty + "(1)")}', f'    eat({a}.len())', '}']
                return ['{', f'    val {a} = {ty}(1)', f'    eat({a}.k)', '}']
            if deep:
                # a list is copied by `.copy()` only (E0328)
                return ['{', f'    val {a} = {_deep(ty + "(1)")}', f'    val {b} = {a}.copy()',
                        f'    eat({b}.len())', '}']
            return ['{', f'    val {a} = {ty}(1)', f'    val {b} = {a}', f'    eat({b}.k)', '}']
        if how == 'dropfn':
            return [f'{name}_ends_{rw}()']
        if how == 'late':
            return [f'{name}_via_{rw}()']
        if how in VALUE_FORMS:
            fn, f, g = f'{name}_does_{rw}', f'held{uid}', f'again{uid}'
            if how == 'namearg':
                return [f'run_fn({fn})']
            if how in ('outer', 'outerlam'):
                return [f'{how}_{name}_{rw}()']
            bind = f'    val {f} = func() {{ {fn}() }}' if how in ('lam', 'lamarg') else f'    val {f} = {fn}'
            use = {'val': [f'    {f}()'], 'lam': [f'    {f}()'],
                   'alias': [f'    val {g} = {f}', f'    {g}()'],
                   'valarg': [f'    run_fn({f})'], 'lamarg': [f'    run_fn({f})']}[how]
            return ['{', bind] + use + ['}']
        if how in UNFOLLOWED_FORMS:
            lst = f'ulist_{name}_{rw}'
            if how == 'ulist':
                return [f'{lst}[0]()']
            if how == 'ufield':
                return [f'ufield_{name}_{rw}.f()']
            if how == 'uglobal':
                return [f'{name}_hook_{rw}()']
            if how == 'uresult':
                return [f'give_fn({lst})()']
            if how == 'uarg':
                return [f'run_fn({lst}[0])']
            if how == 'ucallee':
                return [f'{name}_fire_{rw}()']
            if how == 'uvar':
                return ['{', f'    var held{uid} = {lst}[0]', f'    held{uid}()', '}']
            return ['{', f'    val call{uid} = func(f: func() -> Void) {{ f() }}',
                    f'    call{uid}({lst}[0])', '}']
        if how in LOCK_VALUE_FORMS:
            return [f'{how}_{name}.f()']
        if how in PROMISED_FORMS:
            fn, f = f'{name}_does_{rw}', f'held{uid}'
            if how == 'tscell':
                return [f'tscell_{name}_{rw}[0]()']
            if how == 'tshold':
                return [f'tshold_{name}_{rw}.f()']
            if how == 'tsglobal':
                return [f'{name}_safe_{rw}()']
            if how == 'tsarg':
                return [f'run_safe({fn})']
            if how == 'tslam':
                return [f'run_safe(func() {{ {fn}() }})']
            if how == 'tsval':
                return ['{', f'    val {f}: threadsafe func() -> Void = {fn}', f'    {f}()', '}']
            return ['{', f'    val {f} = {fn}', f'    run_safe({f})', '}']
        if how == 'int':
            return [f'eat({name})']
        if how == 'intfn':
            return [f'eat({name}_get())']
        if how == 'lockfn':
            return [f'{name}_poke()']
        if how == 'guard':
            g, q = f'guard{uid}', f'held{uid}'
            return ['{', f'    val {g} = {name}.lock()', f'    val {q}: shared Cell = {g}.get()',
                    f'    {q}.v = 7' if w else f'    eat({q}.v)', '}']
        raise ValueError(form)
    if ':' in form:
        kind, wrap = form.split(':')
        ty, _, call = KW[wrap]
        if kind == 'k':
            return [f'eat({call.format(x=name)})']
        if kind in ('kguard', 'krguard', 'kvault'):
            g = f'guard{uid}'
            take = {'kguard': 'lock()', 'krguard': 'read()', 'kvault': 'm.lock()'}[kind]
            return ['{', f'    val {g} = {name}.{take}',
                    f'    eat({call.format(x=g + ".get()")})', '}']
        if kind == 'krecv':
            q = f'got{uid}'
            return [f'val {q}: {ty} = {name}.recv()', f'eat({call.format(x=q)})']
    if form == 'global_read':
        return ['eat(global_cell.v)']
    if form == 'global_store':
        return ['write_global_cell()']
    if form == 'direct':
        return [f'{name}.v = 7'] if w else [f'eat({name}.v)']
    if form == 'method':
        return [f'{name}.bump()'] if w else [f'eat({name}.peek())']
    if form == 'field':
        return [f'{name}.c.v = 7'] if w else [f'eat({name}.c.v)']
    if form == 'fmethod':
        return [f'{name}.c.bump()'] if w else [f'eat({name}.c.peek())']
    if form == 'hmethod':
        return [f'{name}.bump()']
    if form == 'elem':
        return [f'{name}[0].v = 7'] if w else [f'eat({name}[0].v)']
    if form == 'tuple':
        a, k = f'part{uid}', f'num{uid}'
        return [f'val ({a}, {k}) = {name}', f'{a}.v = {k}' if w else f'eat({a}.v + {k})']
    if form == 'weak':
        s = f'strong{uid}'
        return [f'val {s} = {name}.shared()', f'if {s} != null {{',
                f'    {s}.v = 7' if w else f'    eat({s}.v)', '}']
    if form == 'guard':
        g, q = f'guard{uid}', f'held{uid}'
        return ['{', f'    val {g} = {name}.lock()', f'    val {q}: shared Cell = {g}.get()',
                f'    {q}.v = 7' if w else f'    eat({q}.v)', '}']
    if form == 'relock':
        # two unnamed guards of one lock in one full expression: the second
        # waits for the first, which lives to the end of the expression
        return [f'eat({name}.lock().get().v + {name}.lock().get().v)']
    if form == 'gheld':
        # through an object the lock holds by value: all it reaches is
        # reached under the guard
        g = f'guard{uid}'
        return ['{', f'    val {g} = {name}.lock()',
                f'    {g}.get().bump()' if w else f'    eat({g}.get().c.v)', '}']
    if form == 'take':
        # the handle taken out of the aggregate, and used
        q = f'taken{uid}'
        return [f'val {q} = {name}.c', f'{q}.v = 7' if w else f'eat({q}.v)']
    if form == 'recvh':
        q = f'got{uid}'
        return [f'val {q}: shared Cell = {name}.recv()', f'{q}.v = 7' if w else f'eat({q}.v)']
    if form == 'recvw':
        q = f'job{uid}'
        return [f'var {q}: Work = {name}.recv()', f'{q}.run()']
    if form in ('rguard', 'wguard'):
        g, q = f'guard{uid}', f'held{uid}'
        how = 'read' if form == 'rguard' else 'write'
        return ['{', f'    val {g} = {name}.{how}()', f'    val {q}: shared Cell = {g}.get()',
                f'    {q}.v = 7' if w else f'    eat({q}.v)', '}']
    if form in ('touch', 'look', 'locked', 'slip', 'detach'):
        return [f'{form}({name})']
    if form == 'var':
        return [f'{name} = {name} + 1'] if w else [f'eat({name})']
    if form == 'vlam':
        # by a closure the thread makes and gives to a function that calls it
        return [f'run_fn(func() {{ {name} = {name} + 1 }})'] if w else \
            [f'run_fn(func() {{ eat({name}) }})']
    raise ValueError(form)


# What a `shared` handle may name on any thread (manual 6.9.8).
SYNC_DECLS = {'flag', 'chan', 'mutex', 'mutexof', 'mutexh', 'rwlock', 'hchan', 'wchan', 'cmutex',
              'cchan', 'crwlock'}


# `--made` (#2214): a new cell is made by a function, `Maker.cell(0)` (a
# `static func` named through its type) or `make_cell(0)`, where the other
# writings say `shared Cell(0)`. The function is given a number and uses
# no global, so the object is as new as the one of the expression: the
# run, its races and the documented verdict are those of the program
# without it.
MADE_HELPERS = '''object Maker {
    static func cell(v: Int) -> shared Cell {
        val c = shared Cell(v)
        return c
    }
}

func make_cell(v: Int) -> shared Cell {
    return shared Cell(v)
}
'''


def made():
    return os.environ.get('THREAD_FUZZ_MADE') == '1'


def wrapped():
    return os.environ.get('THREAD_FUZZ_WRAPPED') == '1'


def joined():
    return os.environ.get('THREAD_FUZZ_JOINED') == '1'


# `--joined` (#1840): the functions a program gives a handle to do their work
# in a task that is over before they return.
JOINED_HELPERS = {
    'touch': '''func touch(c: shared Cell) {
    val inner = spawn("touching") {
        c.v = c.v + 1
        return 0
    }
    await inner
}
''',
    'look': HELPERS['look'].replace('''    call_sink(eat, c.v + glance(c))
''', '''    val inner = spawn("looking") {
        return c.v + glance(c)
    }
    call_sink(eat, await inner)
'''),
}
assert 'spawn' in JOINED_HELPERS['look']


def started():
    return os.environ.get('THREAD_FUZZ_STARTED') == '1'


STARTED_HELPERS = '''func run_it(f: func() -> Void) {
    f()
}
'''
# How the n-th task with no handle (in the order the program is written)
# is started: its lambda is called at once, handed to a function that
# calls it, written as the argument of that function, or called by a
# second lambda.
STARTED_SHAPES = ('call', 'hand', 'arg', 'relay')


def started_fits(prog):
    # (not with a plain list in the program: a closure and a task may only
    # borrow one, E0328)
    return started() and not any(x[0] == 'decl' and x[1] == 'pair' for x in _walk(prog.body))


def started_view(prog, lines):
    """The program as the documented rule reads it under `--started`: a
    lambda that is handed to a function may be run any number of times
    (6.9.8), so the task it starts is a task started in a loop. A lambda
    that is only called runs where it is called. Such a spawn is marked
    (a fourth part, `lambda`): what its task names from outside is named
    by a closure. Returns the program and the lines of its statements."""
    if not started_fits(prog):
        return prog, lines
    out_lines = dict(lines)
    n = [0]

    def same(new, old):
        out_lines[id(new)] = lines.get(id(old), 0)
        return new

    def go(stmts):
        res = []
        for s in stmts:
            k = s[0]
            if k in ('spawn', 'spawnr'):
                how = None
                if k == 'spawn' and not s[1]:
                    how = STARTED_SHAPES[n[0] % 4]
                    n[0] += 1
                t = same((k, s[1], go(s[2])) + tuple(s[3:]) + (('lambda',) if how else ()), s)
                res.append(same(('loop', [t]), s) if how in ('hand', 'arg') else t)
            elif k in ('loop', 'if0', 'pfor'):
                res.append(same((k, go(s[1])) + tuple(s[2:]), s))
            else:
                res.append(s)
        return res

    return prog.like(go(prog.body)), out_lines


# The `tally` helpers of the `--lent` writing: a `Tally` holds a part that
# is never copied, so a list or a map of them lends its entries, and two
# functions make the one-entry map.
LENT_TALLY = HELPERS['tally'].replace('''interface Meter {''', '''nocopy object Seal {
    var k: Int
    init() {
        self.k = 0
    }
}

interface Meter {''').replace('''    var part: Part
    init() {
        self.n = 0
''', '''    var part: Part
    var seal: Seal
    init() {
        self.n = 0
        self.seal = Seal()
''') + '''
func tally_map() -> Map[Int, Tally] {
    var m: Map[Int, Tally] = Map()
    m.put(0, Tally())
    return m
}

func meter_map() -> Map[Int, Meter] {
    var m: Map[Int, Meter] = Map()
    m.put(0, Tally())
    return m
}
'''
assert LENT_TALLY.count('Seal') == 3


def lent_elements():
    """`--lent` with `--elements` (#2410): the lists whose elements the
    turns of a parallel `for` use hold objects that the list lends (a
    `Tally` with a part that is never copied), and each element is reached
    as `xs.get(k)` or `xs.get_unchecked(k)` where the other writings say
    `xs[k]`: the turn's own element is `xs.get(q)`. The same trees and the
    same documented verdict as `--elements`. Not with `--views`, `--twins`
    or `--pointers`."""
    return lent() and os.environ.get('THREAD_FUZZ_ELEMENTS') == '1' and \
        os.environ.get('THREAD_FUZZ_VIEWS') != '1' and not twins() and \
        os.environ.get('THREAD_FUZZ_POINTERS') != '1'


def mapped():
    """`--mapped`, with `--lent` and `--elements` (#2575): each plain list of
    `--elements`, and each row of a grid, is the value of a map: `xs.get(0)`
    where the other writings say `xs`, and `for (k, row) in grid` for the
    loop over the rows. The same trees and the same documented verdict: a
    list in a map has the elements any list has."""
    return lent_elements() and os.environ.get('THREAD_FUZZ_MAPPED') == '1'


def _lent_element_helper(text):
    out = text.replace('[Int]', '[Tally]').replace('[0, 0]', '[Tally(), Tally()]')
    assert out != text
    return out


LENT_ELEMENT_HELPERS = {
    'board': _lent_element_helper(HELPERS['board']),
    'slots': _lent_element_helper(HELPERS['slots']),
    'sum_ints': _lent_element_helper(HELPERS['sum_ints']).replace('total += x\n', 'total += x.peek()\n'),
}
assert 'x.peek()' in LENT_ELEMENT_HELPERS['sum_ints']


def twins():
    return os.environ.get('THREAD_FUZZ_TWINS') == '1'


def second():
    """`--second` (#2429), with `--twins`: see SECOND_NAMES."""
    return twins() and os.environ.get('THREAD_FUZZ_SECOND') == '1'


# `--second` (#2429): the object that holds a list is made behind a `shared`
# handle, and the function is given another handle to it, made in one of
# these ways before the call. The loop, and so its races, are the same.
#   way: (the lines before the call, the handle given)
SECOND_NAMES = {
    'one': ([], '{a}'),
    'bound': (['val {n} = {a}'], '{n}'),
    'bound_twice': (['val {n}a = {a}', 'val {n} = {n}a'], '{n}'),
    'copy': ([], '{a}.copy()'),
    'assigned': (['var {n} = shared Slots()', '{n} = {a}'], '{n}'),
    'element': (['val {n} = [{a}]'], '{n}[0]'),
    'closure': (['val {n} = func(k: shared Slots) { {call} }'], '{a}'),
}
# The shapes whose places are both reached through a handle.
SECOND_SHAPES = ('method', 'one_name', 'wrap')


# `--twins` (#2305): a parallel `for` over a range whose body only uses the
# plain lists is written in a function, and the list its turns write is
# given to the function under two names. The ways are those a caller has:
# the receiver and an argument, the list and the object that holds it. The
# function reads through either name, so the loop is the loop it was.
#   shape: (the function, the place written, the place read, the call)
TWIN_SHAPES = {
    'method': ('func {f}(o: Slots{ps})', 'self.xs', 'o.xs', '{a}.{f}({a}{bs})'),
    'method_list': ('func {f}(o: [Int]{ps})', 'self.xs', 'o', '{a}.{f}({a}.xs{bs})'),
    'free_list': ('func {f}(var w: [Int], o: Slots{ps})', 'w', 'o.xs', '{f}({a}.xs, {a}{bs})'),
    'free_obj': ('func {f}(var w: Slots, o: [Int]{ps})', 'w.xs', 'o', '{f}({a}, {a}.xs{bs})'),
    'wrap': ('func {f}(o: Slots{ps})', 'self.xs', 'o.xs', '{a}.wrap_{f}({a}{bs})'),
    'one_name': ('func {f}(o: Slots{ps})', 'self.xs', 'self.xs', '{a}.{f}({a}{bs})'),
}


def _decl_line(how, name, of, handles=False):
    h = 'shared ' if handles and how.split(':')[0] in SYNC_DECLS else ''
    if how == 'new' and made():
        return f'val {name} = ' + ('Maker.cell(0)' if sum(map(ord, name)) % 2 else 'make_cell(0)')
    if how == 'counter':
        return f'val {name} = make_counter()'
    if ':' in how:
        kind, wrap = how.split(':')
        ty, make, _ = KW[wrap]
        if kind == 'kw':
            return f'val {name}: {ty} = {make.format(c=of)}'
        if kind == 'cmutex':
            return f'val {name} = {h}Mutex[{ty}]({make.format(c=of)})'
        if kind == 'crwlock':
            return f'val {name} = {h}RWLock[{ty}]({make.format(c=of)})'
        if kind == 'cvault':
            return f'val {name} = shared Vault[{ty}](Mutex[{ty}]({make.format(c=of)}))'
        return f'val {name} = {h}Channel[{ty}](8)'
    if how in ('vobj', 'viface') and lent():
        return _lent_decl(name, 'Tally' if how == 'vobj' else 'Meter')
    return {
        'new': f'val {name} = shared Cell(0)',
        'alias': f'val {name} = {of}',
        'parcel': f'val {name} = Parcel({of})',
        'field_alias': f'val {name} = {of}.c',
        'element_alias': f'val {name} = {of}[0]',
        'holder': f'val {name} = shared Holder({of})',
        'vholder': f'var {name} = Holder({of})',
        'list': f'val {name} = shared [{of}]',
        'pair': f'val {name} = [{of}, {of}]',
        'tuple': f'val {name} = ({of}, 1)',
        'weak': f'val {name} = {of}.weak()',
        'var': f'var {name} = 0',
        'vobj': f'var {name} = Tally()',
        'viface': f'var {name}: Meter = Tally()',
        'flag': f'val {name} = {h}AtomicBool.new(false)',
        'chan': f'val {name} = {h}Channel[Int](4)',
        'mutex': f'val {name} = {h}Mutex(shared Cell(0))',
        'mutexof': f'val {name} = {h}Mutex({of})',
        'mutexh': f'val {name} = {h}Mutex(Holder({of}))',
        'rwlock': f'val {name} = {h}RWLock(shared Cell(0))',
        'hchan': f'val {name} = {h}Channel[shared Cell](4)',
        # an interface value whose object holds the handle, and its channel
        'work': f'val {name}: Work = Job({of})',
        'wchan': f'val {name} = {h}Channel[Work](4)',
    }[how]


def _walk(stmts):
    """Every statement of a tree."""
    for s in stmts:
        yield s
        if s[0] in ('spawn', 'spawnr'):
            yield from _walk(s[2])
        elif s[0] in ('loop', 'if0', 'pfor', 'each'):
            yield from _walk(s[1])


def _global_lines(prog):
    """The declarations of the globals, and the functions that use them
    (those the program calls)."""
    out = []
    init = {'cell': 'shared Cell(0)', 'int': '1',
            'lock': ('shared ' if prog.handles else '') + 'Mutex(shared Cell(0))'}
    for group in prog.globals:
        if prog.split and len(group) > 1:
            out.append(f"val ({', '.join(n for n, _ in group)}) = "
                       f"({', '.join(init[k] for _, k in group)})")
        else:
            out += [f'val {n} = {init[k]}' for n, k in group]
    used = {(s[1][2:], s[2], s[3]) for s in _walk(prog.body) if s[0] == 'acc' and s[1].startswith('g:')}
    if prog.deep and any(how == 'direct' for how, _, _ in used):
        out += ['object Plain {', '    val k: Int', '}']
    used |= {('fn', n, rw) for how, n, rw in used if how == 'fn2'}
    used |= {('drop', n, rw) for how, n, rw in used if how == 'dropfn'}
    used |= {('does', n, rw) for how, n, rw in used
             if how in VALUE_FORMS + UNFOLLOWED_FORMS + PROMISED_FORMS}
    used |= {('hook', n, rw) for how, n, rw in used if how in ('uglobal', 'ucallee')}
    used |= {('lockfn', n, rw) for how, n, rw in used if how in LOCK_VALUE_FORMS}
    for how, n, rw in sorted(used):
        does = [f'{n}.v = {n}.v + 1'] if rw == 'w' else [f'eat({n}.v)']
        ty = f'{how.capitalize()}{rw.upper()}{n}'
        if how in ('drop', 'copy'):
            out += [f'object {ty} {{', '    val k: Int', f'    {how} {{'] + \
                   ['        ' + x for x in does] + ['    }', '}']
        elif how == 'init':
            out += [f'object {ty} {{', '    var k: Int', '    init() {', '        self.k = 1'] + \
                   ['        ' + x for x in does] + ['    }', '}']
        elif how == 'dropfn':
            if prog.deep:
                out += [f'func {n}_ends_{rw}() {{',
                        f'    val made = {_deep(f"Drop{rw.upper()}{n}(1)")}',
                        '    eat(made.len())', '}']
            else:
                out += [f'func {n}_ends_{rw}() {{', f'    val made = Drop{rw.upper()}{n}(1)',
                        '    eat(made.k)', '}']
        elif how == 'late':
            # the function that does it comes after the one that names it
            out += [f'func {n}_via_{rw}() {{', f'    run_fn({n}_late_{rw})', '}',
                    f'func {n}_late_{rw}() {{'] + ['    ' + x for x in does] + ['}']
        if how == 'does':
            out += [f'func {n}_does_{rw}() {{'] + ['    ' + x for x in does] + ['}']
        if how == 'tsglobal':
            out += [f'val {n}_safe_{rw}: threadsafe func() -> Void = {n}_does_{rw}']
        if how == 'fn':
            out += ([f'func {n}_set() {{', f'    {n}.v = {n}.v + 1', '}'] if rw == 'w' else
                    [f'func {n}_get() -> Int {{', f'    return {n}.v', '}'])
        elif how == 'fn2':
            out += ([f'func {n}_set2() {{', f'    {n}_set()', '}'] if rw == 'w' else
                    [f'func {n}_get2() -> Int {{', f'    return {n}_get()', '}'])
        elif how == 'intfn':
            out += [f'func {n}_get() -> Int {{', f'    return {n}', '}']
        elif how == 'arg':
            out += [f'func {n}_hand() {{', f'    touch({n})', '}']
        elif how == 'lockfn':
            out += [f'func {n}_poke() {{', f'    val guard = {n}.lock()',
                    '    val q: shared Cell = guard.get()', '    q.v = q.v + 1', '}']
    # the globals that hold a function, after every function, and the
    # functions that call them
    for how, n, rw in sorted(used):
        if how == 'hook':
            out.append(f'val {n}_hook_{rw}: func() -> Void = {n}_does_{rw}')
    for how, n, rw in sorted(used):
        if how == 'ucallee':
            out += [f'func {n}_fire_{rw}() {{', f'    {n}_hook_{rw}()', '}']
    return out


def model_view(prog, lines=None, documented=False):
    """A program with globals as the two statements below read it: every
    global is a local of the first thread declared before everything else,
    which is what it is to a run (one object, made before any task). A cell
    global is the cell, a lock global a lock that holds a new cell, or the
    object stored in it from the `gstore` on. With `documented` the uses of
    cell and `Int` globals are left out: `_global_verdict` judges those.
    Returns the program and the lines of its statements."""
    lines = lines or {}
    if prog.turn_globals:
        prog, lines = turn_view(prog, lines)
    if not prog.globals:
        return prog, lines
    kinds = prog.global_kinds()
    out_lines = dict(lines)
    stored = {s[1] for s in _walk(prog.body) if s[0] == 'gstore'}

    def same(new, old):
        out_lines[id(new)] = lines.get(id(old), 0)
        return new

    def go(stmts):
        res = []
        for s in stmts:
            k = s[0]
            if k == 'gstore':
                res.append(same(('decl', 'mutexof', s[1], s[2]), s))
            elif k == 'acc' and s[1].startswith('g:'):
                how, name, rw = s[1][2:], s[2], s[3]
                if kinds[name] == 'lock':
                    res.append(same(('acc', 'locked' if how in ('lockfn',) + LOCK_VALUE_FORMS
                                     else 'guard', name, rw), s))
                elif kinds[name] == 'cell' and not documented:
                    form = {'direct': 'direct', 'method': 'method'}.get(how) or \
                        ('touch' if rw == 'w' else 'direct')
                    res.append(same(('acc', form, name, rw), s))
            elif k in ('spawn', 'spawnr'):
                res.append(same((k, s[1], go(s[2])) + tuple(s[3:]), s))
            elif k in ('loop', 'if0', 'pfor'):
                res.append(same((k, go(s[1])) + tuple(s[2:]), s))
            else:
                res.append(s)
        return res

    head = []
    for name, kind in sorted(kinds.items()):
        if kind == 'cell' and not documented:
            head.append(('decl', 'new', name, None))
        elif kind == 'lock' and name not in stored:
            head.append(('decl', 'mutex', name, None))
    return Prog(head + go(prog.body), prog.note, prog.handles, deep=prog.deep), out_lines


# ---- globals used by the turns of a parallel `for` through functions (#2325)

TURN_WRITES_BY_FUNCTION = ('fn', 'fn2', 'val', 'arg', 'drop', 'cfn', 'put', 'ownfn', 'locked',
                           'lockhere', 'sort', 'bput')
TURN_READS_BY_FUNCTION = ('fn', 'fn2', 'val', 'arg', 'drop', 'cfn', 'first', 'len', 'lockhere',
                          'bsize')
# The declarations whose value is, or may hold, a lock, a channel or an
# atomic, or hides what it holds.
TURN_LOCKISH = ('mutex', 'mutexof', 'mutexh', 'rwlock', 'flag', 'chan', 'hchan', 'wchan', 'work',
                'viface', 'global', 'parcel')


def turn_view(prog, lines):
    """A program with `tg` statements as a run reads it: a `tvar` or a
    `tcell` is a cell of the first thread declared before everything else,
    a `tlist` a list of two elements, and the lock a lock that holds the
    cell of its `tvar`. Returns the program and the lines."""
    out_lines = dict(lines)
    lock_of = {v: k for k, v in prog.turn_lock.items()}

    def same(new, old):
        out_lines[id(new)] = lines.get(id(old), 0)
        return new

    def go(stmts):
        res = []
        for s in stmts:
            if s[0] == 'tg':
                how, name, rw = s[1], s[2], s[3]
                if how in ('locked', 'lockhere'):
                    res.append(same(('acc', 'guard', lock_of[name], rw), s))
                elif how in ('fill', 'beside'):
                    loop = same(('pfor', [same(('elem', name, 'own'), s)]), s)
                    if how == 'fill':
                        res.append(loop)
                    else:
                        task = f'?lent{len(out_lines)}'
                        res += [same(('spawn', task, [same(('elem', name, 'const'), s)]), s), loop,
                                same(('await', task), s)]
                elif how in ('sum', 'at'):
                    res.append(same(('elem', name, 'iter' if how == 'sum' else 'const'), s))
                elif how in ('own', 'ownfn', 'first', 'len', 'put', 'sort'):
                    res.append(same(('elem', name, {'ownfn': 'own', 'first': 'const'}.get(how, how)),
                                    s))
                else:
                    res.append(same(('acc', 'direct', name, rw), s))
            elif s[0] in ('spawn', 'spawnr'):
                res.append(same((s[0], s[1], go(s[2])) + tuple(s[3:]), s))
            elif s[0] in ('loop', 'if0', 'pfor'):
                res.append(same((s[0], go(s[1])) + tuple(s[2:]), s))
            else:
                res.append(s)
        return res

    head = []
    for name, kind in prog.turn_globals:
        if kind in ('tvar', 'tcell', 'tbook'):
            head.append(('decl', 'new', name, None))
        elif kind == 'tlist':
            head.append(('slots', name, 'list'))
    for lock, var in sorted(prog.turn_lock.items()):
        head.append(('decl', 'mutexof', lock, var))
    out = prog.like(head + go(prog.body), turn_globals=[], turn_lock={})
    return out, out_lines


def turn_strip(prog):
    """The program without its `tg` statements."""
    def go(stmts):
        res = []
        for s in stmts:
            if s[0] == 'tg':
                continue
            if s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2])) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1])) + tuple(s[2:])
            res.append(s)
        return res
    return prog.like(go(prog.body), turn_globals=[], turn_lock={})


def _turn_owned(prog, loop):
    """The `tg` lists of which the turns of LOOP, a loop outside every
    task, use only what is theirs (#3284): a turn writes its own element,
    and neither the body nor a function it runs uses the list otherwise.
    Not where one lock lets the turns run one at a time, which leaves
    nothing to compare."""
    if any(s[0] == 'turnlock' for s in _walk(loop[1])):
        return set()
    own = {s[2] for s in loop[1] if s[0] == 'tg' and s[1] == 'own'}
    return own - {s[2] for s in _walk(loop[1]) if s[0] == 'tg' and s[1] != 'own'}


def _turn_checked_verdict(prog, lines):
    """Why a marked program is rejected for a `tg` global (`E0380`), or
    None: a task may not write one, and may not read one that some function
    writes, whatever lock is held (a global is guarded only when it is
    itself a lock). A turn may write its own element of a list that no
    other code of the turns uses and that the program gives no other name
    (`_turn_owned`, #3284)."""
    # (`--renamed`: a write under another name is no reason to refuse a read,
    # as in _global_verdict)
    written = {s[2] for s in _walk(prog.body)
               if s[0] == 'tg' and s[3] == 'w' and s[2] not in prog.turn_routes}
    named_twice = {s[2] for s in _walk(prog.body) if s[0] == 'tg' and s[1] == 'beside'}

    def judge(stmts, in_task, owned=frozenset()):
        for s in stmts:
            r = None
            if s[0] == 'tg' and (s[2] in named_twice and s[1] in ('fill', 'beside')):
                return (f'a loop writes the global {s[2]}, which a task may reach under another '
                        f'name: line {lines.get(id(s), 0)}')
            if s[0] == 'tg' and s[1] == 'own' and s[2] in owned - named_twice:
                continue
            if s[0] == 'tg' and in_task:
                line = lines.get(id(s), 0)
                if s[3] == 'w':
                    return f'a task writes the global {s[2]}: line {line}'
                if s[2] in written:
                    return f'a task reads the global {s[2]}, which is written: line {line}'
            elif s[0] in ('spawn', 'spawnr'):
                r = judge(s[2], True)
            elif s[0] == 'pfor':
                r = judge(s[1], True, frozenset() if in_task else _turn_owned(prog, s))
            elif s[0] in ('loop', 'if0'):
                r = judge(s[1], in_task)
            if r:
                return r
        return None
    return judge(prog.body, False)


# The declarations whose value is a lock with a guard: it is let go where the
# guard ends.
TURN_SCOPED = ('mutex', 'mutexof', 'mutexh', 'rwlock')


def turn_locks(prog, loop):
    """What of LOOP may be a lock (manual 6.9.8), by the id of its
    statement: 'scoped', a lock that is let go where its guard ends, or
    'hand', what may be a lock made by hand, held from there on: a channel,
    an atomic, a wait for another task, or a value that may hold one of
    these. A lock the turn makes orders nothing."""
    kinds = {}
    for s in _walk(prog.body):
        if s[0] == 'decl':
            kinds[s[2]] = s[1]
        elif s[0] == 'pfor' and len(s) > 2:
            kinds[s[3]] = 'alias'       # the loop variable: a handle of the list
    inside = {s[2] for s in _walk(loop[1]) if s[0] == 'decl'}
    inside |= {s[1] for s in _walk(loop[1]) if s[0] in ('spawn', 'spawnr') and s[1]}
    inside |= {s[2] for s in _walk(loop[1]) if s[0] in ('awaitr', 'turnlock')}
    global_kinds = prog.global_kinds() if prog.globals else {}

    def of_name(name):
        if name is None or name in inside:
            return None
        kind = kinds.get(name)
        if kind in TURN_SCOPED:
            return 'scoped'
        return 'hand' if kind is None or kind in TURN_LOCKISH or hides(kind) else None

    def of(s):
        k = s[0]
        if k == 'tg':
            return 'scoped' if s[1] in ('locked', 'lockhere') else None
        if k == 'acc' and s[1].startswith('g:'):
            return 'scoped' if global_kinds.get(s[2]) == 'lock' else 'hand'
        if k == 'acc':
            return 'hand' if hides(s[1]) else of_name(s[2])
        if k == 'decl':
            return 'hand' if hides(s[1]) else of_name(s[3])
        if k == 'turnlock':
            return 'scoped'
        if k in ('set', 'wait', 'send', 'sendh', 'sendn', 'sendk', 'recv', 'drain'):
            return 'hand'
        if k in ('await', 'awaitr') and s[1] not in inside:
            return 'hand'
        return None
    return {id(s): of(s) for s in _walk(loop[1]) if of(s)}


def turn_ordered_at(prog, loop, use):
    """Could a lock order the turns of LOOP at the `tg` statement USE, as a
    build without the checker asks (manual 6.9.8, #3811)? A guard is held
    there; or what may be a lock made by hand came before it; or only some
    turns come there and a lock may have chosen them; or it runs at a time
    the place does not show, and the body uses a lock at all."""
    if use[1] in ('locked', 'lockhere') or (loop[1] and loop[1][0][0] == 'turnlock'):
        return True
    locks = turn_locks(prog, loop)
    by_hand = 'hand' in locks.values()
    # A `drop` block, and a function that is only named.
    if use[1] in ('drop', 'val', 'arg') and locks:
        return True
    # What a turn may only read, a lock made by hand anywhere may keep apart.
    if use[3] == 'r' and by_hand:
        return True
    met = set()

    def go(stmts, some):
        """The answer at USE in STMTS; None when it is not there."""
        for s in stmts:
            if s is use:
                return 'hand' in met or (some and (bool(met) or by_hand))
            if id(s) in locks:
                met.add(locks[id(s)])
            if s[0] in ('spawn', 'spawnr'):
                got = go(s[2], some)
            elif s[0] in ('loop', 'if0', 'pfor', 'each'):
                if s[0] != 'if0' and any(x is use for x in _walk(s[1])):
                    # (a round before may have used it)
                    met.update(locks[id(x)] for x in _walk(s[1]) if id(x) in locks)
                got = go(s[1], some or s[0] == 'if0')
            else:
                got = None
                some = some or s[0] == 'continue'
            if got is not None:
                return got
        return None
    return bool(go(loop[1], False))


def turn_default_verdict(prog, lines):
    """Why a build with no marker rejects a program for what the turns of
    a parallel `for` do to a `tg` global, or None (#2325): a turn writes
    one by name (`E0208`); or, where no lock could order the turns
    (`turn_ordered_at`), a function a turn runs writes one, or reads a list
    whose own element the turn writes (`E0380`)."""
    for loop in _walk(prog.body):
        if loop[0] != 'pfor':
            continue
        uses = [s for s in _walk(loop[1]) if s[0] == 'tg']
        for s in uses:
            if s[1] == 'name' and s[3] == 'w':
                return f'a turn writes the global {s[2]}: line {lines.get(id(s), 0)}'
        for s in uses:
            if s[3] == 'w' and s[1] in TURN_WRITES_BY_FUNCTION and not turn_ordered_at(prog, loop, s):
                return (f'a function a turn runs writes the global {s[2]}: '
                        f'line {lines.get(id(s), 0)}')
        own = {s[2] for s in loop[1] if s[0] == 'tg' and s[1] == 'own'}
        for s in uses:
            if s[3] == 'r' and s[1] in TURN_READS_BY_FUNCTION and s[2] in own and \
                    not turn_ordered_at(prog, loop, s):
                return (f'a function a turn runs reads the global {s[2]}, whose own element '
                        f'the turn writes: line {lines.get(id(s), 0)}')
    return None


def turn_gap(prog, lines, racy):
    """Is every race of RACY (those of a default build) one between `tg`
    uses in a parallel `for`, one of them where a lock could order the
    turns? Such a use stays with the checked modes."""
    at = {}
    for loop in _walk(prog.body):
        if loop[0] == 'pfor':
            for s in _walk(loop[1]):
                if s[0] == 'tg':
                    line = lines.get(id(s), 0)
                    at[line] = at.get(line, False) or turn_ordered_at(prog, loop, s)
    return all(a in at and b in at and (at[a] or at[b]) for a, b, _ in racy)


# `--renamed` (#3788): the body of the function that writes the cell global
# {n}, which every turn that calls it writes, under another name.
TURN_ROUTES = {
    'local': ['val c = {n}', 'c.v = c.v + 1'],
    'given': ['{n}_poke({n})'],
    'returned': ['val c = {n}_cell()', 'c.v = c.v + 1'],
    'field': ['val c = {n}_box.c', 'c.v = c.v + 1'],
    'method': ['{n}_box.hit()'],
    'weak': ['val c = {n}.weak().shared()', 'if c != null {{ c.v = c.v + 1 }}'],
    'wrapped': ['val b = TBox({n})', 'b.c.v = b.c.v + 1'],
    'wrapped_method': ['val b = TBox({n})', 'b.hit()'],
    # an element that no turn chooses (#3794)
    'element': ['val c = {n}_all[1]', 'c.v = c.v + 1'],
    'element_given': ['{n}_poke({n}_all[1])'],
    'each': ['for c in {n}_all {{', '    c.v = c.v + 1', '}}'],
    'each_given': ['for c in {n}_all {{', '    {n}_poke(c)', '}}'],
    'counted': ['for k in range(2) {{', '    val c = {n}_all[k]', '    c.v = c.v + 1', '}}'],
    'swept': ['{n}_sweep({n}_all)'],
    # an argument that every turn gives alike, a part of what a call made, a
    # condition on what a call changes (#3806)
    'index_given': ['val c = {n}_at({n}_all, 1)', 'c.v = c.v + 1'],
    'index_given_poke': ['{n}_poke_at(1)'],
    'part_of_call': ['val (c, d) = {n}_both({n})', 'c.v = c.v + 1'],
    'part_of_call_far': ['val (d, c) = {n}_both(shared Cell(0))', '{n}_poke(c)'],
    'object_of_call': ['val b = {n}_boxed({n})', 'b.c.v = b.c.v + 1'],
    'each_changed': ['for c in {n}_all {{', '    if c.v < 1000000 {{ {n}_poke(c) }}', '}}'],
}


def _turn_route_lines(prog):
    """What the routes of `--renamed` use."""
    if not prog.turn_routes:
        return []
    out = ['object TBox {', '    val c: shared Cell', '    init(c: shared Cell) {', '        self.c = c', '    }',
           '    readonly func hit() {', '        val h = self.c', '        h.v = h.v + 1', '    }', '}']
    for n in sorted(prog.turn_routes):
        out += [f'val {n}_box = TBox({n})',
                f'val {n}_all: [shared Cell] = [shared Cell(0), {n}]',
                f'func {n}_sweep(cells: [shared Cell]) {{', '    for c in cells {',
                '        c.v = c.v + 1', '    }', '}',
                f'func {n}_poke(c: shared Cell) {{', '    c.v = c.v + 1', '}',
                f'func {n}_cell() -> shared Cell {{', f'    return {n}', '}',
                f'func {n}_at(cells: [shared Cell], k: Int) -> shared Cell {{', '    return cells[k]', '}',
                f'func {n}_poke_at(k: Int) {{', f'    {n}_poke({n}_all[k])', '}',
                f'func {n}_both(c: shared Cell) -> (shared Cell, shared Cell) {{', f'    return (c, {n})', '}',
                f'func {n}_boxed(c: shared Cell) -> TBox {{', '    return TBox(c)', '}']
    return out


def _turn_lines(prog):
    """The declarations of the `tg` globals and the functions that use
    them (those the program calls)."""
    out = []
    init = {'tvar': 'var {n} = 0', 'tcell': 'val {n} = shared Cell(0)',
            'tlist': 'var {n}: [Int] = [0, 0]', 'tlock': 'val {n} = Mutex(0)',
            'tbook': 'var {n} = TBook()'}
    # `--lent` (#2410): a `tvar` holds a list of one object and a book a
    # map of one, and what was a write of the global is a method that
    # changes the object, called on what `get` lends of it.
    lent_vars = {n for n, kind in prog.turn_globals if kind == 'tvar'} if lent() else set()
    if lent():
        init['tvar'] = 'var {n}: [Tally] = [Tally()]'
    if any(kind == 'tbook' for _, kind in prog.turn_globals) and lent():
        out += ['object TBook {', '    var m: Map[Int, Tally]', '    init() {',
                '        self.m = Map()', '        self.m.put(0, Tally())', '    }',
                '    func putm(x: Int) {', '        self.m.get(0).bump()', '    }',
                '    readonly func size() -> Int {', '        return self.m.get(0).peek()',
                '    }', '}']
    elif any(kind == 'tbook' for _, kind in prog.turn_globals):
        out += ['object TBook {', '    var m: Map[Int, Int]', '    init() {',
                '        self.m = Map()', '    }', '    func putm(x: Int) {',
                '        self.m.put(x, x)', '    }', '    readonly func size() -> Int {',
                '        return self.m.len()', '    }', '}']
    for name, kind in prog.turn_globals:
        out.append(init[kind].format(n=name))
    out += _turn_route_lines(prog)
    lock_of = {v: k for k, v in prog.turn_lock.items()}
    used = {(s[1], s[2], s[3]) for s in _walk(prog.body) if s[0] == 'tg'}
    used |= {('fn', n, rw) for how, n, rw in used if how in ('fn2', 'lockhere')}
    used |= {('look', n, rw) for how, n, rw in used if how in ('val', 'arg') and rw == 'r'}
    used |= {('fn', n, rw) for how, n, rw in used if how in ('val', 'arg') and rw == 'w'}
    for how, n, rw in sorted(used):
        w = rw == 'w'
        bump, value = f'{n} = {n} + 1', n
        if n in lent_vars:
            bump, value = f'{lent_global(n)}.bump()', f'{lent_global(n)}.peek()'
        if how == 'fn':
            out += ([f'func {n}_bump() {{', f'    {bump}', '}'] if w else
                    [f'func {n}_read() -> Int {{', f'    return {value}', '}'])
        elif how == 'look':
            out += [f'func {n}_look() {{', f'    eat({value})', '}']
        elif how == 'drop':
            out += [f'object TDrop{rw.upper()}{n} {{', '    val k: Int', '    drop {',
                    f'        {bump}' if w else f'        eat({value})', '    }', '}']
        elif how == 'locked':
            out += [f'func {n}_locked() {{', f'    val guard = {lock_of[n]}.lock()',
                    f'    {bump}', '}']
        elif how == 'cfn':
            body = [x.format(n=n) for x in TURN_ROUTES[prog.turn_routes[n]]] if n in prog.turn_routes else \
                [f'{n}.v = {n}.v + 1']
            out += ([f'func {n}_set() {{'] + ['    ' + x for x in body] + ['}'] if w else
                    [f'func {n}_get() -> Int {{', f'    return {n}.v', '}'])
        elif how == 'ownfn':
            out += [f'func {n}_set(i: Int) {{', f'    {n}[i] = {n}[i] + 1', '}']
        elif how == 'first':
            out += [f'func {n}_first() -> Int {{', f'    return {n}[0]', '}']
        elif how == 'len':
            out += [f'func {n}_len() -> Int {{', f'    return {n}.len()', '}']
        elif how in ('fill', 'beside'):
            loop = ['    for q in range(2) parallel {', f'        {n}[q] = {n}[q] + 1', '    }', '}']
            out += [f'func {n}_fill() {{'] + loop if how == 'fill' else \
                [f'func {n}_beside(x: [Int]) {{', '    val lent = spawn("lent") {',
                 '        eat(x[0])', '    }'] + loop[:-1] + ['    await lent', '}']
        elif how == 'sum':
            out += [f'func {n}_sum(x: [Int]) -> Int {{', '    var total = 0', '    for v in x {',
                    '        total += v', '    }', '    return total', '}']
        elif how == 'put':
            out += [f'func {n}_put() {{', f'    {n}[0] = {n}[0] + 1', '}']
        elif how == 'sort':
            out += [f'func {n}_sort() {{', f'    {n}.sort()', '}']
        elif how == 'bput':
            out += [f'func {n}_put() {{', f'    {n}.putm(1)', '}']
        elif how == 'bsize':
            out += [f'func {n}_size() -> Int {{', f'    return {n}.size()', '}']
    for how, n, rw in sorted(used):
        if how == 'fn2':
            out += ([f'func {n}_bump2() {{', f'    {n}_bump()', '}'] if rw == 'w' else
                    [f'func {n}_read2() -> Int {{', f'    return {n}_read()', '}'])
    return out


def _turn_acc_lines(prog, how, n, rw, uid):
    w = rw == 'w'
    lock_of = {v: k for k, v in prog.turn_lock.items()}
    if how in ('fn', 'fn2'):
        tail = '2' if how == 'fn2' else ''
        return [f'{n}_bump{tail}()'] if w else [f'eat({n}_read{tail}())']
    if how == 'name' and lent() and dict(prog.turn_globals).get(n) == 'tvar':
        return [f'{lent_global(n)}.bump()'] if w else [f'eat({lent_global(n)}.peek())']
    if how == 'name':
        return [f'{n} = {n} + 1'] if w else [f'eat({n})']
    fn = f'{n}_bump' if w else f'{n}_look'
    if how == 'val':
        return ['{', f'    val held{uid} = {fn}', f'    held{uid}()', '}']
    if how == 'arg':
        return [f'run_fn({fn})']
    if how == 'drop':
        return ['{', f'    val made{uid} = TDrop{rw.upper()}{n}(1)', f'    eat(made{uid}.k)', '}']
    if how == 'locked':
        return [f'{n}_locked()']
    if how == 'lockhere':
        return ['{', f'    val guard{uid} = {lock_of[n]}.lock()',
                f'    {n}_bump()' if w else f'    eat({n}_read())', '}']
    if how == 'cfn':
        return [f'{n}_set()'] if w else [f'eat({n}_get())']
    return {'own': [f'{n}[q] = {n}[q] + 1'], 'ownfn': [f'{n}_set(q)'],
            'fill': [f'{n}_fill()'], 'beside': [f'{n}_beside({n})'],
            'sum': [f'eat({n}_sum({n}))'], 'at': [f'eat({n}[0])'],
            'first': [f'eat({n}_first())'], 'len': [f'eat({n}_len())'], 'put': [f'{n}_put()'],
            'sort': [f'{n}_sort()'], 'bput': [f'{n}_put()'], 'bsize': [f'eat({n}_size())']}[how]


def _global_verdict(prog, lines):
    """Why a program is rejected for a global that is no lock (`E0380`), or
    None: a task may not write one, and may not read one that some function
    writes. Where the write is, and whether anything orders the two, does
    not matter. An `Int` declared with `val` is written by nobody. A write
    is an assignment through the global's name or a method called on it. A
    task that gives the handle to a function that writes through it writes
    the global too (#3664); what other code writes that way is no reason to
    refuse a task that reads it, and is compared with the task it runs
    beside (E0379)."""
    kinds = prog.global_kinds()
    written = {s[2] for s in _walk(prog.body)
               if s[0] == 'acc' and s[1].startswith('g:') and s[3] == 'w' and
               kinds[s[2]] == 'cell' and s[1] != 'g:arg'}

    def judge(stmts, in_task):
        for s in stmts:
            k, line = s[0], lines.get(id(s), 0)
            r = None
            if (k == 'acc' and s[1].startswith('g:') and in_task and
                    s[1][2:] in UNFOLLOWED_FORMS + ('pfield',)):
                # whatever the function does: its type carries no promise
                return f'a task calls a function value it cannot follow: line {line}'
            if k == 'acc' and s[1].startswith('g:') and s[1][2:] in PROMISED_FORMS:
                # the promise covers what the function does, where the value
                # is made, whichever thread then runs it (#2175)
                if s[3] == 'w':
                    return f'a `threadsafe func` writes the global {s[2]}: line {line}'
                if s[2] in written:
                    return (f'a `threadsafe func` reads the global {s[2]}, which is written: '
                            f'line {line}')
                continue
            if k == 'acc' and s[1].startswith('g:') and kinds[s[2]] == 'cell' and in_task:
                if s[3] == 'w':
                    return f'a task writes the global {s[2]}: line {line}'
                if s[2] in written:
                    return f'a task reads the global {s[2]}, which is written: line {line}'
            elif k in ('spawn', 'spawnr'):
                r = judge(s[2], True)
            elif k == 'pfor':
                r = judge(s[1], True)
            elif k in ('loop', 'if0'):
                r = judge(s[1], in_task)
            if r:
                return r
        return None
    return judge(prog.body, False)


# `--receivers` (#2453): every cell is a map behind a `shared` handle,
# written by `put` and read by `get_or`, and of the globals that are cells
# one in three stays such a map, one is an interface value and one a
# StringBuilder, changed and read by their methods. What a call changes is
# then said by the method and not by an assignment: the run, its races and
# the documented verdict are those of the program without it.
RECEIVERS = '''interface Act {
    func hit()
    readonly func count() -> Int
}
object Tick impl Act {
    var n: Int
    init() { self.n = 0 }
    func hit() { self.n += 1 }
    readonly func count() -> Int { return self.n }
}
object Still impl Act {
    val n: Int
    init() { self.n = 0 }
    func hit() {}
    readonly func count() -> Int { return self.n }
}
func table_of(v: Int) -> shared Map[Int, Int] {
    val m = shared Map[Int, Int]()
    m.put(0, v)
    return m
}
'''
_VALUE = r'([A-Za-z_]\w*(?:\[\d+\]|\.\w+(?:\(\))?)*)'


def receivers():
    return os.environ.get('THREAD_FUZZ_RECEIVERS') == '1'


def _as_receivers(src):
    """The program with its cells written as maps, line for line."""
    end = src.index('object Holder {')
    head, text = src[:end], src[end:]
    for name in sorted(set(re.findall(r'^val (gc\d+) = ', text, re.M))):
        kind = int(name[2:]) % 3
        if kind == 1:
            continue
        ty, new, write, read = (('Act', 'Tick()', 'hit()', 'count()') if kind == 2 else
                                ('StringBuilder', 'StringBuilder.new()', 'push_int(1)', 'len()'))
        text = re.sub(rf'^val {name} = .*$', f'var {name}: {ty} = {new}', text, flags=re.M)
        text = re.sub(rf'\b{name}\.v = .*$', f'{name}.{write}', text, flags=re.M)
        text = re.sub(rf'\b(?:touch\({name}\)|{name}\.bump\(\))', f'{name}.{write}', text)
        text = re.sub(rf'\b{name}\.(?:v\b|peek\(\))', f'{name}.{read}', text)
    # The handles, by the names the program gives them.
    cells = set(re.findall(r'\b(\w+)(?:: shared Cell\b| = shared Cell\()', text))
    cells |= set(re.findall(r'\bval \((\w+), \w+\) = ', text))
    more = True
    while more:
        found = {a for a, b in re.findall(r'\bva[lr] (\w+) = (\w+)$', text, re.M) if b in cells}
        found |= {a for a, b in re.findall(r'\bfor (\w+) in (\w+)\b', text) if b != 'range'}
        found |= set(re.findall(r'\bval (strong\d+|taken\d+|pitem\d+) = ', text))
        more = not found <= cells
        cells |= found

    def method(m):
        return m.group(1).split('.')[-1] in cells or m.group(1).endswith(('.c', ']'))

    text = re.sub(_VALUE + r'\.bump\(\)', lambda m: f'{m.group(1)}.put(0, 1)' if method(m) else m.group(0), text)
    text = re.sub(_VALUE + r'\.peek\(\)', lambda m: f'{m.group(1)}.get_or(0, 0)' if method(m) else m.group(0), text)
    text = re.sub(_VALUE + r'\.v \+= 1', r'\1.put(0, 1)', text)
    text = re.sub(_VALUE + r'\.v = (.*)$', r'\1.put(0, \2)', text, flags=re.M)
    text = re.sub(_VALUE + r'\.v\b', r'\1.get_or(0, 0)', text)
    # A cell made from what another holds: the read stays.
    text = re.sub(r'\bshared Cell\(\d+\)', 'shared Map[Int, Int]()', text)
    text = re.sub(r'\bshared Cell\(', 'table_of(', text)
    text = re.sub(r'\bshared Cell\b', 'shared Map[Int, Int]', text)
    return head + text + RECEIVERS


def boxed():
    return os.environ.get('THREAD_FUZZ_BOXED') == '1'


# A lock behind a handle (#3700): `LockBox` for a lock of a cell, `DeepBox`
# for one of an object that holds a cell.
BOXED = '''object LockBox {
    val m: Mutex[shared Cell]
    init(c: shared Cell) { self.m = Mutex(c) }
    readonly func poke() {
        val g = self.m.lock()
        val q: shared Cell = g.get()
        q.v = q.v + 1
    }
}
object DeepBox {
    val m: Mutex[Holder]
    init(h: Holder) { self.m = Mutex(h) }
}
func guarded(g: MutexGuard[shared Cell]) {
    val q: shared Cell = g.get()
    q.v = q.v + 1
}
'''


def hidden():
    return os.environ.get('THREAD_FUZZ_HIDDEN') == '1'


def _as_hidden(src):
    """The boxed program with the lock out of sight (#3702): `locked` is given a
    `threadsafe func` that captured the handle, written where it is given, held
    by a `val` or by a field of an object made there."""
    forms = ('locked(func() {{ {0}.poke() }})', 'if true {{ val hf: threadsafe func() -> Void = func() {{ {0}.poke() }} locked(hf) }}',
             'if true {{ val hh = LockHook(func() {{ {0}.poke() }}) hh.f() }}')
    src = re.sub(r'(?<!func )\blocked\((\w+)\)', lambda m: forms[(m.start() + sum(map(ord, m[1]))) % 3].format(m[1]), src)
    src = src.replace('func locked(m: shared LockBox) {\n    m.poke()\n', 'func locked(f: threadsafe func() -> Void) {\n    f()\n')
    return src + 'object LockHook { val f: threadsafe func() -> Void }\n'


def _as_boxed(src):
    """The program with each lock of a cell the field of an object behind a
    `shared` handle, line for line: `m.lock()` is `m.m.lock()`, and the
    function that is given the lock is given the handle and calls its
    method, or is given a guard of it. Who holds which lock is what it was."""
    names = {}
    for name, arg in re.findall(r'\bval (\w+) = (?:shared )?Mutex\((shared Cell\(\w+\)|cell\w*|Holder\(.+\))\)$', src, re.M):
        names[name] = 'DeepBox' if arg.startswith('Holder(') else 'LockBox'
    for name, box in names.items():
        src = re.sub(rf'\bval {name} = (?:shared )?Mutex\(', f'val {name} = shared {box}(', src)
        src = re.sub(rf'\b{name}\.lock\(\)', f'{name}.m.lock()', src)
        if sum(map(ord, name)) % 3 == 0 and not hidden():
            src = re.sub(rf'\blocked\({name}\)', f'guarded({name}.m.lock())', src)
    if not names:
        return src
    src = re.sub(r'\(m: (?:shared )?Mutex\[shared Cell\]\)', '(m: shared LockBox)', src)
    src = src.replace('func locked(m: shared LockBox) {\n    val g = m.lock()\n    val q: shared Cell = g.get()\n'
                      '    q.v = q.v + 1\n', 'func locked(m: shared LockBox) {\n    m.poke()\n\n\n')
    src = re.sub(r'(func slip\(m: shared LockBox\) \{\n.*)\bm\.lock\(\)', r'\1m.m.lock()', src) + BOXED
    return _as_hidden(src) if hidden() else src


def render(prog):
    if boxed():
        src, lines = _render(prog)
        return _as_boxed(src), lines
    if receivers():
        src, lines = _render(prog.like(split=False))
        return _as_receivers(src), lines
    return _render(prog)


def _render(prog):
    """The program as Iron source, and the line of every statement (by
    identity of its tuple)."""
    takes = getattr(prog, 'takes', False)
    _LENT_MAPS_ONLY[0] = lent() and not _awaited_where_started(prog.body)
    out = (TAKES_PRELUDE if takes else PRELUDE).split('\n')
    # (the `takes` writing has its own `Cell`, and no place of #2168)
    if not takes and any(s[0] == 'acc' and place_of(s) for s in _walk(prog.body)):
        at = PRELUDE.index('object Cell {')
        end = PRELUDE.index('object Holder {')
        out = (PRELUDE[:at] + PLACES_CELL + '\n' + PRELUDE[end:]).split('\n')

    def helpers(stmts):
        for s in stmts:
            if s[0] in ('decl', 'acc') and hides(s[1]):
                yield 'counter'
            if s[0] == 'acc' and s[1] in HELPERS:
                yield s[1]
            elif s[0] == 'acc' and s[1] in ('g:late', 'g:valarg', 'g:namearg', 'g:lamarg',
                                            'g:uarg', 'vlam'):
                yield 'run_fn'
            elif s[0] == 'acc' and s[1] in ('g:ufield', 'g:pfield'):
                yield 'fn_hold'
            elif s[0] == 'acc' and s[1] in ('g:tsfield', 'g:tshold'):
                yield 'safe_hold'
            elif s[0] == 'acc' and s[1] in ('g:tsarg', 'g:tslam', 'g:tsplain'):
                yield 'run_safe'
            elif s[0] == 'tg' and s[1] == 'arg':
                yield 'run_fn'
            elif s[0] == 'acc' and s[1] == 'g:uresult':
                yield 'give_fn'
            elif s[0] == 'acc' and s[1] == 'g:arg':
                yield 'touch'
            elif s[0] == 'decl' and s[1] in ('global', 'parcel'):
                yield 'global_read' if s[1] == 'global' else 'parcel'
            elif s[0] == 'drain':
                yield 'drain'
            elif s[0] == 'decl' and s[1] in ('work', 'wchan'):
                yield 'work'
            elif s[0] == 'decl' and s[1] in ('vobj', 'viface'):
                yield 'tally'
            elif s[0] == 'slots' and s[2] == 'board':
                yield 'board'
            elif s[0] == 'slots' and s[2] == 'list' and twins():
                yield 'slots'
            elif s[0] == 'slots' and s[2] in ('shelf', 'hold'):
                yield 'slots'
                if s[2] == 'hold':
                    yield 'peek'
            elif s[0] == 'elem' and s[2] == 'call':
                yield 'sum_ints'
            elif s[0] == 'elem' and s[2] == 'vcall':
                yield 'poke'
            if s[0] in ('spawn', 'spawnr'):
                yield from helpers(s[2])
            elif s[0] in ('loop', 'if0', 'pfor', 'each'):
                yield from helpers(s[1])
    wanted = set(helpers(prog.body))
    if lent() and any(kind in ('tvar', 'tbook') for _, kind in prog.turn_globals):
        wanted.add('tally')
    if lent_elements() and any(x[0] == 'slots' for x in _walk(prog.body)):
        wanted.add('tally')
    for h in sorted(wanted):
        text = LENT_TALLY if h == 'tally' and lent() else HELPERS[h]
        if lent_elements() and h in LENT_ELEMENT_HELPERS:
            text = LENT_ELEMENT_HELPERS[h]
        if joined() and h in JOINED_HELPERS:
            text = JOINED_HELPERS[h]
        if prog.handles:
            # the parameter is the handle
            text = text.replace('(m: Mutex[', '(m: shared Mutex[').replace('(ch: Channel[',
                                                                           '(ch: shared Channel[')
        out += text.split('\n')
    if made():
        out += MADE_HELPERS.split('\n')
    if started():
        out += STARTED_HELPERS.split('\n')
    out += _global_lines(prog)
    out += _turn_lines(prog)
    main_at = len(out)
    twin_funcs, twin_methods = [], []
    out += ['//iron:borrow', 'func main() {']
    # the function values the first thread binds before anything else
    for how, n, rw in sorted({(s[1][2:], s[2], s[3]) for s in _walk(prog.body)
                              if s[0] == 'acc' and s[1] in ('g:outer', 'g:outerlam')}):
        fn = f'{n}_does_{rw}'
        out.append(f'    val {how}_{n}_{rw} = ' + (f'func() {{ {fn}() }}' if how == 'outerlam' else fn))
    # the places that hold a function the code that runs it cannot follow
    held = {(s[1][2:], s[2], s[3]) for s in _walk(prog.body)
            if s[0] == 'acc' and s[1].startswith('g:') and
            s[1][2:] in UNFOLLOWED_FORMS + LOCK_VALUE_FORMS + _PROMISED_HELD}
    for n, rw in sorted({(n, rw) for how, n, rw in held if how in _ULIST_USERS}):
        out.append(f'    val ulist_{n}_{rw}: [func() -> Void] = [{n}_does_{rw}]')
    for how, n, rw in sorted(held):
        if how == 'ufield':
            out.append(f'    val ufield_{n}_{rw} = FnHold({n}_does_{rw})')
        elif how in LOCK_VALUE_FORMS:
            out.append(f'    val {how}_{n} = {"SafeHold" if how == "tsfield" else "FnHold"}({n}_poke)')
        elif how == 'tscell':
            out.append(f'    val tscell_{n}_{rw}: [threadsafe func() -> Void] = [{n}_does_{rw}]')
        elif how == 'tshold':
            out.append(f'    val tshold_{n}_{rw} = SafeHold({n}_does_{rw})')
    uid = [0]
    started_n = [0]
    lines = {}
    works = set()   # bindings of interface type: never copied implicitly
    boards = {s[1] for s in _walk(prog.body) if s[0] == 'slots' and s[2] in ('board', 'again', 'shelf', 'ptr')}
    # `--mapped` (#2575): what is kept in a map of lists
    plain = {s[1] for s in _walk(prog.body) if s[0] == 'slots' and s[2] == 'list'}
    grids = {s[1] for s in _walk(prog.body) if s[0] == 'slots' and s[2] == 'grid'}
    # `--pointers` (#2329): the list behind a pointer in a field
    peeks = {s[1] for s in _walk(prog.body) if s[0] == 'slots' and s[2] == 'hold'}
    # `--twins`: a plain list is the field of an object of its own
    held = {s[1] for s in _walk(prog.body) if s[0] == 'slots' and s[2] == 'list'} if twins() else set()

    def elem_lines(xs, form):
        uid[0] += 1
        if lent_elements():
            # `--lent` with `--elements`: the elements are objects the
            # list lends, and each is reached through `get`.
            get = 'get' if sum(ord(ch) for ch in xs) % 2 else 'get_unchecked'
            return {
                'own': [f'{xs}.{get}(q).bump()'],
                'ownr': [f'eat({xs}.{get}(q).peek())'],
                'len': [f'eat({xs}.len())'],
                'const': [f'eat({xs}.{get}(0).peek())'],
                'calc': [f'eat({xs}.{get}(1 - q).peek())'],
                'call': [f'eat(sum_ints({xs}))'],
                'iter': [f'for x{uid[0]} in {xs} {{', f'    eat(x{uid[0]}.peek())', '}'],
            }[form]
        return {
            'own': [f'{xs}[q] = {xs}[q] + 1'],
            'ownr': [f'eat({xs}[q])'],
            'len': [f'eat({xs}.len())'],
            'const': [f'eat({xs}[0])'],
            'calc': [f'eat({xs}[1 - q])'],
            'call': [f'eat(sum_ints({xs}))'],
            'iter': [f'for x{uid[0]} in {xs} {{', f'    eat(x{uid[0]})', '}'],
            # `--views` (#2323)
            'vconst': [f'{xs}.view_mut()[0] = q'],
            'vbind': [f'val v{uid[0]} = {xs}.view_mut()', f'v{uid[0]}[0] = q'],
            'vcall': [f'poke({xs}.view_mut(), 0, q)'],
            'vown': [f'{xs}.view_mut()[q] = q'],
            'vread': [f'eat({xs}.view_mut()[q])'],
            'spare': [f'{xs}.spare(1)[0] = q', f'{xs}.commit(1)'],
            'rview': [f'eat({xs}.view()[q])'],
        }[form]

    def twin_fits(s):
        body = s[1]
        return (bool(body) and all(e[0] == 'elem' and e[1] in held for e in body) and
                len({e[1] for e in body}) <= 2)

    def twin(s, pad):
        """The loop `s` as a call of a function that has it."""
        body = s[1]
        names = sorted({e[1] for e in body})
        written = [n for n in names if any(e[1] == n and e[2] == 'own' for e in body)]
        a = (written or names)[0]
        rest = [n for n in names if n != a]
        uid[0] += 1
        f = f'turns{uid[0]}'
        tr = random.Random(f'{len(twin_funcs)}:{body!r}')
        shape = tr.choice(sorted(SECOND_SHAPES if second() else TWIN_SHAPES))
        sig, wpath, rpath, call = TWIN_SHAPES[shape]
        ps = bs = ''
        if rest:
            ps = (', var p: Slots' if rest[0] in written else ', p: Slots')
            bs = ', ' + rest[0]
        if second():
            sig = sig.replace('o: Slots', 'o: shared Slots')
            ps = ', p: shared Slots' if rest else ''
        text = [sig.format(f=f, ps=ps) + ' {', '    for q in range(2) parallel {']
        for e in body:
            if e[1] != a:
                xs = 'p.xs'
            elif e[2] == 'own' or tr.random() < 0.3:
                xs = wpath
            else:
                xs = rpath
            text += ['        ' + ln for ln in elem_lines(xs, e[2])]
            lines[id(e)] = len(out) + 1
        text += ['    }', '}']
        if shape == 'wrap':
            text += [f'func wrap_{f}(o: {"shared " if second() else ""}Slots{ps}) {{',
                     f'    self.{f}(o{", p" if rest else ""})', '}']
        if wpath.startswith('self'):
            twin_methods.extend('    ' + ln for ln in text)
        else:
            twin_funcs.extend(text)
        if second():
            way = tr.choice(sorted(SECOND_NAMES))
            before, given = SECOND_NAMES[way]
            n = f'named{uid[0]}'
            made = call.replace('({a}{bs})', '(' + ('k' if way == 'closure' else given) + '{bs})')
            made = made.format(f=f, a=a, bs=bs, n=n)
            made_lines = [ln.replace('{call}', made).replace('{n}', n).replace('{a}', a) for ln in before]
            return '\n'.join(pad + ln for ln in made_lines + [f'{n}({a})' if way == 'closure' else made])
        return pad + call.format(f=f, a=a, bs=bs)

    def block(stmts, ind, depth, task):
        pad = '    ' * ind
        for s in stmts:
            lines[id(s)] = len(out) + 1
            k = s[0]
            if k == 'decl':
                if s[1] == 'work':
                    works.add(s[2])
                if s[1] != 'global':
                    out.append(pad + _decl_line(s[1], s[2], s[3], prog.handles))
            elif k == 'acc':
                uid[0] += 1
                out.extend(pad + ln for ln in _acc_lines(s[1], s[2], s[3], uid[0], prog.deep,
                                                         getattr(prog, 'takes', False), place_of(s)))
            elif k == 'tg':
                uid[0] += 1
                out.extend(pad + ln for ln in _turn_acc_lines(prog, s[1], s[2], s[3], uid[0]))
            elif k == 'spawn':
                uid[0] += 1
                # `--started` (#2353): a task with no handle is started by
                # a lambda: one called at once, handed to a function that
                # calls it, written as the argument of that function, or
                # called by a second lambda. The lambda has returned when
                # the next statement runs and the task has not: the run,
                # its races and the documented verdict are those of the
                # spawn written as a statement.
                start = None
                if started_fits(prog) and not s[1]:
                    start = (STARTED_SHAPES[started_n[0] % 4], f'start{uid[0]}')
                    started_n[0] += 1
                    out.append(pad + ('run_it(func() {' if start[0] == 'arg'
                                      else f'val {start[1]} = func() {{'))
                    pad += '    '
                    ind += 1
                head = f'val {s[1]} = ' if s[1] else ''
                out.append(pad + f'{head}spawn("task{uid[0]}") {{')
                block(s[2], ind + 1, depth, True)
                out.append(pad + '    return 0')
                out.append(pad + '}')
                if start:
                    ind -= 1
                    pad = pad[4:]
                    how, f = start
                    out.append(pad + ('})' if how == 'arg' else '}'))
                    if how == 'call':
                        out.append(pad + f'{f}()')
                    elif how == 'hand':
                        out.append(pad + f'run_it({f})')
                    elif how == 'relay':
                        out.append(pad + f'val go_{f} = func() {{')
                        out.append(pad + f'    {f}()')
                        out.append(pad + '}')
                        out.append(pad + f'go_{f}()')
            elif k == 'spawnr':
                uid[0] += 1
                out.append(pad + f'val {s[1]} = spawn("task{uid[0]}") {{')
                block(s[2], ind + 1, depth, True)
                out.append(pad + f'    return {s[3]}')
                out.append(pad + '}')
            elif k == 'awaitr':
                out.append(pad + f'val {s[2]} = await {s[1]}')
            elif k == 'pfor' and twins() and not task and len(s) == 2 and twin_fits(s):
                # (the lines of its statements are set to this one)
                out.extend(twin(s, pad).split('\n'))
            elif k == 'pfor':
                # `--wrapped` (#2301): the loop is written in a lambda that
                # is called at once, or in a task that is awaited at once.
                # The first thread waits for it either way: the run, its
                # races and the documented verdict are those of the loop
                # written as a statement.
                wrap = None
                # (not with a plain list in the program: a closure and a
                # task may only borrow one, E0328)
                if wrapped() and not any(x[0] == 'decl' and x[1] == 'pair'
                                         for x in _walk(prog.body)):
                    uid[0] += 1
                    wrap = ('lambda', f'pwrap{uid[0]}') if uid[0] % 2 else ('task', f'pwrap{uid[0]}')
                    out.append(pad + (f'val {wrap[1]} = func() {{' if wrap[0] == 'lambda'
                                      else f'val {wrap[1]} = spawn("{wrap[1]}") {{'))
                    pad += '    '
                    ind += 1
                out.append(pad + (f'for {s[3]} in {s[2]} parallel {{' if len(s) > 2
                                  else 'for q in range(2) parallel {'))
                block(s[1], ind + 1, depth, True)
                out.append(pad + '}')
                if wrap:
                    ind -= 1
                    pad = pad[4:]
                    if wrap[0] == 'task':
                        out.append(pad + '    return 0')
                    out.append(pad + '}')
                    out.append(pad + (f'{wrap[1]}()' if wrap[0] == 'lambda' else f'await {wrap[1]}'))
            elif k == 'sendk':
                out.append(pad + f'{s[1]}.send({KW[s[3]][1].format(c=s[2])})')
            elif k == 'await':
                out.append(pad + f'await {s[1]}')
            elif k == 'set':
                out.append(pad + f'{s[1]}.set(true)')
            elif k == 'wait':
                if s[2] == 'while':
                    out.extend([pad + f'while not {s[1]}.get() {{', pad + '}'])
                else:
                    out.extend([pad + 'while true {', pad + f'    if {s[1]}.get() {{',
                                pad + '        break', pad + '    }', pad + '}'])
            elif k == 'send':
                out.append(pad + f'{s[1]}.send(0)')
            elif k == 'sendh':
                # (an interface value is sent as an explicit copy, E0328)
                out.append(pad + f'{s[1]}.send({s[2]}{".copy()" if s[2] in works else ""})')
            elif k == 'sendn':
                value = '0'
                if len(s) == 3:
                    read = s[2]
                    assert read[:2] == ('acc', 'direct') and read[3] == 'r'
                    lines[id(read)] = lines[id(s)]
                    value = f'{read[2]}.v'
                out.append(pad + f'{s[1]}.send(shared Cell({value}))')
            elif k == 'gstore':
                out.append(pad + f'{s[1]}.lock().set({s[2]})')
            elif k == 'turnlock':
                out.append(pad + f'val {s[2]} = {s[1]}.lock()')
            elif k == 'slots' and mapped() and s[2] in ('list', 'grid'):
                out.append(pad + f'var {s[1]} = Map[Int, [Tally]]()')
                for key in range(2 if s[2] == 'grid' else 1):
                    out.append(pad + f'{s[1]}.put({key}, [Tally(), Tally()])')
            elif k == 'slots':
                out.append(pad + {'list': f'val {s[1]} = shared Slots()' if second() else f'var {s[1]} = Slots()' if twins()
                                  else f'var {s[1]}: [Tally] = [Tally(), Tally()]' if lent_elements()
                                  else f'var {s[1]}: [Int] = [0, 0]',
                                  'board': f'val {s[1]} = shared Board()',
                                  'again': f'val {s[1]} = {s[-1]}',
                                  'shelf': f'var {s[1]} = Slots()',
                                  'ptr': f'val {s[1]}: *Slots = {s[-1]}',
                                  'hold': f'val {s[1]} = Peek({s[-1]})',
                                  'grid': f'var {s[1]}: [[Tally]] = [[Tally(), Tally()], [Tally(), Tally()]]'
                                  if lent_elements() else f'var {s[1]}: [[Int]] = [[0, 0], [0, 0]]'}[s[2]])
            elif k == 'each':
                out.append(pad + (f'for (key_{s[3]}, {s[3]}) in {s[2]} {{' if mapped() and s[2] in grids
                                  else f'for {s[3]} in {s[2]} {{'))
                block(s[1], ind + 1, depth, task)
                out.append(pad + '}')
            elif k == 'elem':
                xs = s[1] + ('.xs' if s[1] in boards or s[1] in held else
                             '.src.xs' if s[1] in peeks else '')
                if '.' in s[1]:
                    # a row of a grid
                    xs = ('{}.get({})' if mapped() else '{}[{}]').format(*s[1].split('.'))
                elif mapped() and s[1] in plain:
                    xs += '.get(0)'
                out.extend(pad + ln for ln in elem_lines(xs, s[2]))
            elif k == 'recv':
                out.append(pad + f'{s[1]}.recv()')
            elif k == 'drain':
                out.append(pad + f'drain({s[1]})')
            elif k == 'loop':
                out.append(pad + f'for {"ijk"[depth]} in range(2) {{')
                block(s[1], ind + 1, depth + 1, task)
                out.append(pad + '}')
            elif k == 'if0':
                out.append(pad + f'if {"ijk"[depth - 1]} == 0 {{')
                block(s[1], ind + 1, depth, task)
                out.append(pad + '}')
            elif k == 'continue':
                out.append(pad + 'continue')
            else:
                raise ValueError(k)

    block(prog.body, 1, 0, False)
    out.append('}')
    if twin_funcs or twin_methods:
        out[main_at:main_at] = twin_funcs
        end = out.index('}', out.index('object Slots {'))
        out[end:end] = twin_methods
        lines = {k: v + len(twin_funcs) + len(twin_methods) for k, v in lines.items()}
    return '\n'.join(out) + '\n', lines


# ------------------------------------------------- 1. the run and its races

class _Cell:
    n = 0

    def __init__(self):
        _Cell.n += 1
        self.id = _Cell.n


class _Var(_Cell):
    pass


class _Holder:
    def __init__(self, c):
        self.c = c


class _List:
    def __init__(self, c):
        self.c = c


class _Tuple:
    def __init__(self, c):
        self.c = c


class _Weak:
    def __init__(self, c):
        self.c = c


class _Mutex(_Cell):
    def __init__(self, c):
        super().__init__()
        self.c = c


class _Flag:
    def __init__(self):
        self.sets = []
        self.waits = []


class _Chan:
    def __init__(self):
        self.sends = []
        self.recvs = []


class _Task:
    def __init__(self, tid):
        self.tid = tid
        self.last = None
        self.done = False
        self.locks = frozenset()
        # the turns of parallel `for` loops this thread runs in: one run of
        # a loop -> which of its turns. A task started in a turn is in it.
        self.turns = {}


class Event:
    __slots__ = ('id', 'tid', 'place', 'write', 'locks', 'line', 'what', 'form')

    def __init__(self, i, tid, place, write, locks, line, what):
        self.id, self.tid, self.place, self.write = i, tid, place, write
        self.locks, self.line, self.what = locks, line, what
        self.form = ''


class Run:
    """One run of a program: its events and the happens-before edges."""

    def __init__(self, prog, lines=None):
        self.events = []
        self.after = {}          # event id -> ids that happen after it, directly
        self.tasks = []
        self.flags = []
        self.chans = []
        self.lines = lines or {}
        self.stuck = False
        main = _Task(0)
        self.tasks.append(main)
        live = [self._thread(main, prog.body, {}, 0)]
        self._spawned = live
        while live:
            before = len(self.events)
            done_before = sum(t.done for t in self.tasks)
            for co in list(live):
                try:
                    next(co)
                except StopIteration:
                    live.remove(co)
            if len(self.events) == before and sum(t.done for t in self.tasks) == done_before \
                    and live:
                # every thread left is waiting for ever; a task that only
                # waits for a handle nobody sends is no fault of the program
                self.stuck = any(not t.done and not getattr(t, 'idle', False) for t in self.tasks)
                break
        self._signals()

    # -- events
    def _event(self, task, stmt, place=None, write=False, what=''):
        e = Event(len(self.events), task.tid, place, write, task.locks,
                  self.lines.get(id(stmt), 0), what)
        if stmt is not None and stmt[0] == 'acc':
            e.form = stmt[1]
        self.events.append(e)
        self.after[e.id] = set()
        if task.last is not None:
            self.after[task.last].add(e.id)
        task.last = e.id
        return e

    def _thread(self, task, body, env, depth, result=None):
        self._event(task, None, what='start')
        env = dict(env)
        yield from self._block(task, body, env, [])
        task.result = env.get(result)
        self._event(task, None, what='end')
        task.done = True

    @staticmethod
    def _hidden_cell(x):
        """The cell the closure in X writes."""
        while not isinstance(x, _Cell) or isinstance(x, _Mutex):
            x = x.c
        return x

    def _block(self, task, stmts, env, counters):
        """Runs STMTS; returns 'continue' when one was reached."""
        for s in stmts:
            k = s[0]
            if k == 'decl' and hides(s[1]):
                kind = s[1].split(':')[0]
                src = env.get(s[3])
                env[s[2]] = (_Cell() if kind == 'counter' else _Holder(src) if kind == 'kw'
                             else _Mutex(src) if kind in ('cmutex', 'crwlock', 'cvault')
                             else self._new(_Chan(), self.chans))
            elif k == 'decl':
                how, name, of = s[1], s[2], s[3]
                src = env.get(of)
                env[name] = {
                    'new': lambda: _Cell(), 'alias': lambda: src, 'global': lambda: _Cell(),
                    'parcel': lambda: _Holder(src), 'field_alias': lambda: src.c,
                    'element_alias': lambda: src.c,
                    'holder': lambda: _Holder(src), 'vholder': lambda: _Holder(src),
                    'list': lambda: _List(src), 'pair': lambda: _List(src),
                    'tuple': lambda: _Tuple(src),
                    'weak': lambda: _Weak(src), 'var': lambda: _Var(),
                    'vobj': lambda: _Var(), 'viface': lambda: _Var(),
                    'flag': lambda: self._new(_Flag(), self.flags),
                    'chan': lambda: self._new(_Chan(), self.chans),
                    'mutex': lambda: _Mutex(_Cell()), 'mutexof': lambda: _Mutex(src),
                    'mutexh': lambda: _Mutex(src),
                    'rwlock': lambda: _Mutex(_Cell()),
                    'hchan': lambda: self._new(_Chan(), self.chans),
                    'wchan': lambda: self._new(_Chan(), self.chans),
                    'work': lambda: _Holder(src),
                }[how]()
            elif k == 'acc':
                yield from self._access(task, s, env)
            elif k in ('spawn', 'spawnr'):
                child = _Task(len(self.tasks))
                child.turns = dict(task.turns)
                self.tasks.append(child)
                e = self._event(task, s, what='spawn')
                child.last = e.id
                if s[1]:
                    env[s[1]] = child
                self._spawned.append(self._thread(child, s[2], dict(env), 0,
                                                  s[3] if k == 'spawnr' else None))
            elif k in ('await', 'awaitr'):
                child = env[s[1]]
                while not child.done:
                    yield
                e = self._event(task, s, what='await')
                self.after[child.last].add(e.id)
                if k == 'awaitr':
                    env[s[2]] = child.result
            elif k == 'sendk':
                e = self._event(task, s, what='send')
                e.form = self._hidden_cell(env[s[2]])
                env[s[1]].sends.append(e)
            elif k == 'turnlock':
                # held from here to the end of the turn
                task.locks = task.locks | {(env[s[1]].id, 'w')}
            elif k == 'slots':
                if s[2] == 'grid':
                    for row in ('0', '1'):
                        env[f'{s[1]}.{row}'] = (_Cell(), _Cell())
                else:
                    # (a pointer is its object under another name)
                    env[s[1]] = env[s[3]] if s[2] in ('again', 'ptr', 'hold') else (_Cell(), _Cell())
            elif k == 'elem':
                # the element of each index is a place of its own
                q = env.get('?q', 0)
                at = {'own': [q], 'ownr': [q], 'len': [], 'const': [0], 'calc': [1 - q],
                      'call': [0, 1], 'iter': [0, 1], 'put': [0], 'sort': [0, 1],
                      # (spare and commit change the list as a whole)
                      'vconst': [0], 'vbind': [0], 'vcall': [0], 'vown': [q], 'vread': [q],
                      'spare': [0, 1], 'rview': [q]}[s[2]]
                for i in at:
                    w = s[2] in ('own', 'put', 'sort', 'vconst', 'vbind', 'vcall', 'vown', 'spare')
                    self._event(task, s, ('cell', env[s[1]][i].id), w,
                                'write' if w else 'read').form = 'elem:' + s[2]
            elif k == 'pfor':
                # two turns on two threads, both over before the loop is
                kids = []
                self.loops = getattr(self, 'loops', 0) + 1
                for turn_no in range(2):
                    child = _Task(len(self.tasks))
                    child.turns = dict(task.turns)
                    child.turns[self.loops] = turn_no
                    self.tasks.append(child)
                    child.last = self._event(task, s, what='spawn').id
                    turn = dict(env)
                    turn['?q'] = len(kids)      # the loop variable of this turn
                    if len(s) > 2:
                        turn[s[3]] = env[s[2]].c
                    self._spawned.append(self._thread(child, s[1], turn, 0))
                    kids.append(child)
                while not all(c.done for c in kids):
                    yield
                e = self._event(task, s, what='await')
                for c in kids:
                    self.after[c.last].add(e.id)
            elif k == 'set':
                env[s[1]].sets.append(self._event(task, s, what='set'))
            elif k == 'wait':
                flag = env[s[1]]
                while not flag.sets:
                    yield
                flag.waits.append(self._event(task, s, what='wait'))
            elif k == 'send':
                env[s[1]].sends.append(self._event(task, s, what='send'))
            elif k == 'sendh':
                e = self._event(task, s, what='send')
                e.form = env[s[2]]              # what the value is
                env[s[1]].sends.append(e)
            elif k == 'sendn':
                if len(s) == 3:
                    yield from self._access(task, s[2], env)
                e = self._event(task, s, what='send')
                e.form = _Cell()                # an object of this send alone
                env[s[1]].sends.append(e)
            elif k == 'recv':
                ch = env[s[1]]
                while len(ch.sends) <= len(ch.recvs):
                    yield
                ch.recvs.append(self._event(task, s, what='recv'))
            elif k == 'drain':
                # a callee starts a task nobody joins, which takes one
                # handle from the channel and writes through it
                child = _Task(len(self.tasks))
                child.turns = dict(task.turns)
                child.idle = True
                self.tasks.append(child)
                child.last = self._event(task, s, what='spawn').id

                def body(child=child, ch=env[s[1]], s=s):
                    self._event(child, None, what='start')
                    while len(ch.sends) <= len(ch.recvs):
                        yield
                    cell = ch.sends[len(ch.recvs)].form
                    cell = cell if isinstance(cell, _Cell) else cell.c
                    ch.recvs.append(self._event(child, s, what='recv'))
                    self._event(child, s, ('cell', cell.id), True, 'write').form = 'drained'
                    child.done = True
                self._spawned.append(body())
            elif k == 'loop':
                for i in range(2):
                    yield from self._block(task, s[1], dict(env), counters + [i])
            elif k == 'each':
                for row in ('0', '1'):
                    turn = dict(env)
                    turn[s[3]] = env[f'{s[2]}.{row}']
                    yield from self._block(task, s[1], turn, counters)
            elif k == 'if0':
                if counters[-1] == 0:
                    r = yield from self._block(task, s[1], dict(env), counters)
                    if r == 'continue':
                        return r
            elif k == 'continue':
                return 'continue'
        return None

    def _new(self, x, where):
        where.append(x)
        return x

    def _access(self, task, s, env):
        form, name, rw = s[1], s[2], s[3]
        x = env.get(name)
        w = rw == 'w'
        if hides(form):
            kind = form.split(':')[0]
            if kind == 'kglobal':
                if not hasattr(self, 'kglobal'):
                    self.kglobal = _Cell()
                self._event(task, s, ('cell', self.kglobal.id), True, 'closure call').form = form
            elif kind == 'krecv':
                while len(x.sends) <= len(x.recvs):
                    yield
                cell = x.sends[len(x.recvs)].form
                x.recvs.append(self._event(task, s, what='recv'))
                self._event(task, s, ('cell', cell.id), True, 'closure call').form = form
            elif kind in ('kguard', 'krguard', 'kvault'):
                held = task.locks
                task.locks = held | {(x.id, 'r' if kind == 'krguard' else 'w')}
                self._event(task, s, ('cell', self._hidden_cell(x).id), True, 'locked closure call')
                task.locks = held
            elif kind == 'kdetach':
                child = _Task(len(self.tasks))
                child.turns = dict(task.turns)
                self.tasks.append(child)
                child.last = self._event(task, s, what='spawn').id

                def body(child=child, cell=self._hidden_cell(x), s=s):
                    self._event(child, None, what='start')
                    self._event(child, s, ('cell', cell.id), True, 'closure call in detached task')
                    self._event(child, None, what='end')
                    child.done = True
                    yield
                self._spawned.append(body())
            else:
                self._event(task, s, ('cell', self._hidden_cell(x).id), True, 'closure call')
        elif form in ('recvh', 'recvw'):
            while len(x.sends) <= len(x.recvs):
                yield
            cell = x.sends[len(x.recvs)].form
            cell = cell if isinstance(cell, _Cell) else cell.c
            w = w or form == 'recvw'
            x.recvs.append(self._event(task, s, what='recv'))
            self._event(task, s, ('cell', cell.id), w, 'write' if w else 'read').form = form
        elif is_var_form(form):
            if w:
                self._event(task, s, ('var', x.id), False, 'read')
            self._event(task, s, ('var', x.id), w, 'write' if w else 'read')
        elif form in ('guard', 'gheld', 'locked', 'rguard', 'wguard', 'relock'):
            # (`relock` never gets this far in a real run: it waits on
            # itself. It is counted as one access so that the run goes on.)
            # a lock held to write excludes every other holder; held to
            # read, only the writers
            held = task.locks
            task.locks = held | {(x.id, 'r' if form == 'rguard' else 'w')}
            self._event(task, s, ('cell', x.c.id), w or form == 'locked', 'locked access')
            task.locks = held
        elif form == 'detach':
            child = _Task(len(self.tasks))
            child.turns = dict(task.turns)
            self.tasks.append(child)
            e = self._event(task, s, what='spawn')
            child.last = e.id
            cell = x

            def body(child=child, cell=cell, s=s):
                self._event(child, None, what='start')
                self._event(child, s, ('cell', cell.id), True, 'write in detached task')
                self._event(child, None, what='end')
                child.done = True
                yield
            self._spawned.append(body())
        else:
            # `slip` takes the handle out of the lock and writes after the
            # temporary guard is gone: an access that holds no lock.
            cell = x.c if not isinstance(x, _Cell) or isinstance(x, _Mutex) else x
            write = w or form in WRITE_ONLY
            self._event(task, s, ('cell', cell.id), write, 'write' if write else 'read')
        yield from ()

    # -- the signal edges, known once every thread has run
    def _signals(self):
        for f in self.flags:
            # A load that returns the stored value read *a* store of it. With
            # one store it is that one; with several, the first of one
            # thread's, and none when two threads store.
            if f.sets and len({e.tid for e in f.sets}) == 1:
                for wait in f.waits:
                    self.after[f.sets[0].id].add(wait.id)
        for c in self.chans:
            if len({e.tid for e in c.sends}) == 1 and len({e.tid for e in c.recvs}) <= 1:
                for send, recv in zip(c.sends, c.recvs):
                    self.after[send.id].add(recv.id)

    def _reach(self):
        memo = {}

        def go(i):
            if i not in memo:
                memo[i] = set()
                acc = set()
                for j in self.after[i]:
                    acc.add(j)
                    acc |= go(j)
                memo[i] = acc
            return memo[i]
        import sys
        sys.setrecursionlimit(max(10000, sys.getrecursionlimit()))
        return {e.id: go(e.id) for e in self.events}

    def races(self):
        """Every pair of accesses that is a data race, as (event, event)."""
        reach = self._reach()
        by_place = {}
        for e in self.events:
            if e.place is not None:
                by_place.setdefault(e.place, []).append(e)
        out = []
        for evs in by_place.values():
            for i, a in enumerate(evs):
                for b in evs[i + 1:]:
                    if a.tid == b.tid or not (a.write or b.write):
                        continue
                    if any(i == j and 'w' in (m, n) for i, m in a.locks for j, n in b.locks):
                        continue
                    if b.id in reach[a.id] or a.id in reach[b.id]:
                        continue
                    out.append((a, b))
        return out


def races(prog, lines=None, turns=False):
    """The data races of PROG as [(line, line, how)], without repeats; `how`
    names the two ways the place was reached, the task-side one last when
    one side is the first thread. With TURNS, only the races between two
    turns of one parallel `for` (the tasks a turn starts are in the turn):
    what a build with no marker and `--borrow-check=off` rejects (#2216)."""
    seen, out = set(), []
    prog, lines = model_view(prog, lines)
    run = Run(prog, lines)
    for a, b in run.races():
        if a.tid > b.tid:
            a, b = b, a
        if turns:
            ta, tb = run.tasks[a.tid].turns, run.tasks[b.tid].turns
            if not any(k in tb and tb[k] != v for k, v in ta.items()):
                continue
        key = (a.line, b.line, f'{a.form}/{b.form}' + ('' if a.tid == 0 else ' (two tasks)'))
        if key not in seen:
            seen.add(key)
            out.append(key)
    return sorted(out)


# ------------------------------------- 2. what the checker is documented to do
#
# The same question, with what the checker can know. One thread is walked
# statement by statement along one path (each `if` either way, a loop for
# up to three turns); `open` holds the tasks that may still be running,
# which is every task started and not ended by an ordering the manual says
# is followed. An access conflicts with an access of a task in `open` when
# the two places may be the same, one of them writes, and they do not hold
# the same lock.
#
# Which place an access names:
#   - a local strong handle, or a copy of one by name: the object of its
#     declaration (one object per declaration; one per turn of a loop only
#     when the declaration makes a new object that nothing else holds);
#   - reached through a field, an element, a tuple part, a `weak` handle or
#     a guard: some object of the type, which may be any object except one
#     that a confined local holds;
#   - a `var`: its cell, a new one for each turn.

_UNKNOWN = None


class _Access:
    __slots__ = ('kind', 'key', 'write', 'lock', 'line', 'form', 'name', 'own', 'free', 'via',
                 'place')

    def __init__(self, kind, key, write, lock, line, form, name=None, own=(False, False),
                 via=None):
        self.kind, self.key, self.write = kind, key, write
        self.lock, self.line, self.form = lock, line, form
        # A new object only this thread (and the tasks it starts) holds: no
        # other thread reaches it by any path. `free`: as the thread being
        # walked sees it, where an object it sends on a channel is handed
        # over. `own`: as a task still running holds it, where a handle
        # that was sent anywhere may come back.
        self.free, self.own = own
        # the channel a received handle came from
        self.via = via
        # how the place is written, when not as `h.v` (#2168)
        self.place = None
        # the binding it goes through, when that binding can reach a
        # `shared` object that can be written
        self.name = name


class _Inst:
    """One task that was started."""

    def __init__(self, stmt):
        self.stmt = stmt
        self.accs = []        # its accesses and those of the tasks it started
        self.unended = False  # it may leave a task running
        self.signal = None    # (signal id, True when in the followed shape)
        self.gone = []        # the objects it handed to another thread
        self.late = []        # its accesses its signal does not end: to a `var`, and
        #                       after the signal to objects of its own
        self.rest = None      # what stays open of it once its signal was seen


class _Stop(Exception):
    pass


class _Paths:
    """Every way through the branches: `choose()` answers each `if` in
    turn, and `more()` moves to the next combination."""

    def __init__(self):
        self.bits, self.at = [], 0

    def choose(self):
        if self.at == len(self.bits):
            self.bits.append(False)
        self.at += 1
        return self.bits[self.at - 1]

    def more(self):
        self.bits = self.bits[:self.at]
        while self.bits and self.bits[-1]:
            self.bits.pop()
        if not self.bits:
            return False
        self.bits[-1] = True
        self.at = 0
        return True


# The ways to use an aggregate that keep what it reaches where it is.
IN_PLACE = {'field', 'fmethod', 'hmethod', 'elem'}


def _new_only(prog):
    """The channels that only ever carry new objects (#1408): every send on
    one is a `sendn`, and it is given to no function. What a `recv` takes
    from such a channel is an object nothing else names."""
    new, other = set(), set()

    def walk(stmts):
        for s in stmts:
            if s[0] == 'sendn':
                new.add(s[1])
            elif s[0] in ('sendh', 'drain'):
                other.add(s[1])
            elif s[0] in ('spawn', 'spawnr'):
                walk(s[2])
            elif s[0] in ('loop', 'if0', 'pfor'):
                walk(s[1])
    walk(prog.body)
    return new - other


def _uses(prog):
    """name -> how often it is copied, stored or handed to a task that is
    never joined, and the spawns that capture it; and `seen`: for each
    name, how it was declared, the loops and tasks around its declaration,
    how often it is named, and the forms of its accesses."""
    kept, captured, users, sent = {}, {}, {}, set()
    seen = {}

    def note(name):
        return seen.setdefault(name, {'how': None, 'of': None, 'at': None, 'named': 0,
                                      'forms': set()})

    def go(stmts, spawn, path=()):
        for s in stmts:
            if s[0] == 'decl':
                note(s[2]).update(how=s[1], of=s[3], at=path)
                if s[3]:
                    note(s[3])['named'] += 1
            elif s[0] == 'acc':
                note(s[2])['named'] += 1
                note(s[2])['forms'].add(s[1])
            elif s[0] == 'sendh':
                note(s[2])['named'] += 1
            if s[0] == 'decl' and s[3]:
                kept[s[3]] = kept.get(s[3], 0) + 1
                if spawn is not None:
                    captured.setdefault(s[3], set()).add(spawn)
            elif s[0] == 'sendn':
                users.setdefault(s[1], set()).add(spawn)
                if len(s) == 3:
                    go([s[2]], spawn, path)
            elif s[0] == 'sendh':
                # handed over, not kept: nothing of the sender holds it after
                sent.add(s[2])
                users.setdefault(s[1], set()).add(spawn)
                if spawn is not None:
                    captured.setdefault(s[2], set()).add(spawn)
            elif s[0] == 'drain':
                users.setdefault(s[1], set()).add('a task of the callee')
            elif s[0] == 'acc':
                if s[1] in ('recvh', 'recvw'):
                    users.setdefault(s[2], set()).add(spawn)
                if s[1] == 'detach':
                    kept[s[2]] = kept.get(s[2], 0) + 1
                if spawn is not None:
                    captured.setdefault(s[2], set()).add(spawn)
            elif s[0] in ('spawn', 'spawnr'):
                if s[0] == 'spawn' and s[3:] == ('lambda',):
                    # `--started`: a lambda lies between the task and
                    # what it names from outside, and may run more than
                    # once for each time that is declared: what such a
                    # local reaches is not private to it (6.9.8).
                    own = {x[2] for x in _walk(s[2]) if x[0] == 'decl'}
                    for x in _walk(s[2]):
                        for name in ((x[2],) if x[0] in ('acc', 'sendh') else
                                     (x[3],) if x[0] == 'decl' and x[3] else ()):
                            if name not in own:
                                note(name)['lambda'] = True
                go(s[2], id(s) if spawn is None else spawn, path + (id(s),))
            elif s[0] == 'pfor':
                pfors.append(s)
                go(s[1], id(s) if spawn is None else spawn, path + (id(s),))
            elif s[0] == 'loop':
                go(s[1], spawn, path + (id(s),))
            elif s[0] == 'if0':
                go(s[1], spawn, path)
    pfors = []
    go(prog.body, None)
    # The turns of a parallel `for` are threads of their own (#1830): what
    # they name from outside the loop, two threads hold.
    for s in pfors:
        for name, by in captured.items():
            if id(s) in by and id(s) not in (seen[name]['at'] or ()):
                by.add((id(s), 'another turn'))
    return kept, captured, users, sent, seen


def _hidden_verdict(prog, lines):
    """Why a program is rejected for a value that hides state, or None. Such
    a value is not thread-safe (5.3.1): a task may not name one that was
    made outside it, as it is, inside another value or inside a lock; a
    channel that another thread uses may not be sent one; and a function
    may not give one to a task it starts. And a task may not call the
    closure such a value holds, its own included: nothing where the task is
    shows which function that is, and its type is a plain `func` (#1763)."""
    home, uses = {}, {}

    def scan(stmts, chain):
        for s in stmts:
            k = s[0]
            if k == 'decl':
                home[s[2]] = chain
            elif k == 'awaitr':
                home[s[2]] = chain
            elif k == 'sendk' or (k == 'acc' and s[1].startswith('krecv:')):
                uses.setdefault(s[1] if k == 'sendk' else s[2], set()).add(chain)
            if k in ('spawn', 'spawnr'):
                scan(s[2], chain + (id(s),))
            elif k == 'pfor':
                scan(s[1], chain + (id(s),))
            elif k in ('loop', 'if0'):
                scan(s[1], chain)
    scan(prog.body, ())

    def judge(stmts, chain):
        for s in stmts:
            k, line = s[0], lines.get(id(s), 0)
            named = None
            if k == 'decl' and hides(s[1]) and s[3]:
                named = s[3]
            elif k == 'acc' and s[1] == 'kdetach':
                return f'a value that hides state is given to a task by a callee: line {line}'
            elif k == 'acc' and s[1] == 'kglobal':
                if chain:
                    return f'a task reads a global that holds a value hiding state: line {line}'
            elif k == 'acc' and hides(s[1]):
                # every such use calls the closure the value holds, through
                # a field or through a function that does: a function value
                # the task cannot follow, of a type with no promise (#1763)
                if chain:
                    return f'a task calls a function value it cannot follow: line {line}'
                if not s[1].startswith('krecv:'):
                    named = s[2]
            elif k == 'sendk':
                named = s[2]
                if uses[s[1]] != {home[s[1]]}:
                    return f'a value that hides state is sent to another thread: line {line}'
            if named is not None and home[named] != chain:
                return f'a task captures a value that hides state: {named} at line {line}'
            if k in ('spawn', 'spawnr'):
                r = judge(s[2], chain + (id(s),))
            elif k == 'pfor':
                r = judge(s[1], chain + (id(s),))
            elif k in ('loop', 'if0'):
                r = judge(s[1], chain)
            else:
                r = None
            if r:
                return r
        return None
    return judge(prog.body, ())


ELEM_OTHER = ('const', 'calc', 'call', 'iter')
# `--views` (#2323). A writable view of an outer list, and room made in it,
# are a write of the list whatever the turn does with the view; a read-only
# view is a use of the whole list.
ELEM_VIEW_WRITES = ('vconst', 'vbind', 'vcall', 'vown', 'vread', 'spare')
ELEM_VIEW_READS = ('rview',)


def _view_verdict(prog, lines):
    """Why a program is rejected for a writable view a turn takes of a list
    declared outside its parallel `for` (manual 7.4, #2323), or None:
    `view_mut()` hands out the means to write any element, `spare(n)`
    grows the storage and `commit(n)` changes the length, so each is a
    write of the list, as an assignment to an element that is not the
    turn's own is. Turns that run one at a time are held to it too, as
    they are for the assignment."""
    for s in _walk(prog.body):
        if s[0] == 'elem' and s[2] in ELEM_VIEW_WRITES:
            return (f'a turn takes a writable view of {s[1]}, or room in it: '
                    f'line {lines.get(id(s), 0)}')
    return None


ELEM_POINTERS = ('ptr', 'hold')


def _pointer_verdict(prog, lines):
    """Why a program is rejected for a checked pointer that a parallel
    `for` captures (manual 6.9.8, #2329), or None. The pointer, or the
    object that holds it in a field, is declared outside the loop, and a
    turn names it: whatever the turn does with it, and whether or not a
    turn writes what it points to. The turns of a parallel `for` are not
    a task that is over before its starter goes on: they run beside each
    other."""
    far = {s[1] for s in _walk(prog.body) if s[0] == 'slots' and s[2] in ELEM_POINTERS}

    def judge(stmts, turn):
        for s in stmts:
            r = None
            if s[0] == 'elem' and turn and s[1] in far:
                return (f'a parallel `for` captures {s[1]}, which is or holds a checked '
                        f'pointer: line {lines.get(id(s), 0)}')
            if s[0] in ('spawn', 'spawnr'):
                r = judge(s[2], turn)
            elif s[0] in ('loop', 'if0', 'pfor', 'each'):
                r = judge(s[1], turn or s[0] == 'pfor')
            if r:
                return r
        return None
    return judge(prog.body, False)


def _element_verdict(prog, lines):
    """Why a program is rejected for what a turn does with a list whose own
    element a turn writes (manual 7.4, #2215), or None. The body of a
    parallel `for` over a range that writes `xs[q]` may use `xs` as `xs[q]`
    and by `len()` and no other way; an own element written by a parallel
    `for` inside the body is written by every turn of the outer one; and
    when the list is in a `shared` object, the turn may not use another
    binding that may hold the same object: one of the two must hold a new
    object that nothing else holds. Turns that run one at a time (a lock of
    the outer block taken first) are not compared. The variable of a `for`
    over a list of lists that is around the loop is one of those lists in
    place (#2329): a body that writes its own element of one of them may
    use the variable as that list, by its own element and `len()`."""
    holds, second = {}, set()
    rows = {s[3]: s[2] for s in _walk(prog.body) if s[0] == 'each'}
    for s in _walk(prog.body):
        if s[0] == 'slots' and s[2] == 'board':
            holds[s[1]] = s[1]
        elif s[0] == 'slots' and s[2] == 'again':
            holds[s[1]] = holds[s[3]]
            second.add(holds[s[3]])

    used = {s[1] for s in _walk(prog.body) if s[0] == 'elem'}

    def sole(name):
        # The binding holds a new object that nothing else holds: the one
        # binding of its object, or a second binding made from a first that
        # is named nowhere else (the object has moved to it).
        if holds[name] == name:
            return name not in second
        return holds[name] not in used

    def elems(stmts, depth):
        for s in stmts:
            if s[0] == 'elem':
                yield s, depth
            elif s[0] == 'pfor':
                yield from elems(s[1], depth + 1)
            elif s[0] in ('loop', 'if0', 'each'):
                yield from elems(s[1], depth)

    def judge(stmts):
        for s in stmts:
            r = None
            if s[0] == 'pfor' and not (s[1] and s[1][0][0] == 'turnlock'):
                found = list(elems(s[1], 0))
                for e, depth in found:
                    line = lines.get(id(e), 0)
                    if e[2] != 'own':
                        continue
                    if depth:
                        return (f'every turn runs the parallel `for` that writes its own '
                                f'element of {e[1]}: line {line}')
                    for o, _ in found:
                        if o is e:
                            continue
                        if o[1] == e[1]:
                            if o[2] in ELEM_OTHER + ELEM_VIEW_READS:
                                return (f'a turn writes its own element of {e[1]} and reaches '
                                        f'another: line {lines.get(id(o), 0)}')
                        elif e[1] in holds and o[1] in holds and not sole(e[1]) and \
                                not sole(o[1]):
                            return (f'a turn writes its own element through {e[1]} and uses '
                                    f'{o[1]}, which may hold the same object: line {line}')
                        elif rows.get(o[1]) == e[1].split('.')[0] and o[2] in ELEM_OTHER:
                            return (f'a turn writes its own element of a row of {rows[o[1]]} '
                                    f'and reaches another through {o[1]}, a row in place: '
                                    f'line {lines.get(id(o), 0)}')
            if s[0] in ('spawn', 'spawnr'):
                r = judge(s[2])
            elif s[0] in ('loop', 'if0', 'pfor', 'each'):
                r = judge(s[1])
            if r:
                return r
        return None
    return judge(prog.body)


def verdict(prog, lines=None):
    """('accept', '') or ('reject', why) as manual 6.9.8 states the rule."""
    lines = lines or {}
    prog, lines = started_view(prog, lines)
    if prog.turn_globals:
        named = _turn_checked_verdict(prog, lines)
        if named:
            return 'reject', named
        prog = turn_strip(prog)
    view = _view_verdict(prog, lines)
    if view:
        return 'reject', view
    element = _element_verdict(prog, lines)
    if element:
        return 'reject', element
    pointer = _pointer_verdict(prog, lines)
    if pointer:
        return 'reject', pointer
    hidden = _hidden_verdict(prog, lines)
    if hidden:
        return 'reject', hidden
    if prog.globals:
        named = _global_verdict(prog, lines)
        if named:
            return 'reject', named
        prog, lines = model_view(prog, lines, documented=True)
    kept, captured, users, sent, decls = _uses(prog)
    new_only = _new_only(prog)
    sets = {}                   # signal name -> number of set/send statements

    def count(stmts):
        for s in stmts:
            if s[0] in ('set', 'send'):
                sets[s[1]] = sets.get(s[1], 0) + 1
            elif s[0] in ('spawn', 'spawnr'):
                count(s[2])
            elif s[0] in ('loop', 'if0', 'pfor'):
                count(s[1])
    count(prog.body)
    serial = [0]

    def fresh():
        serial[0] += 1
        return serial[0]

    def confined(name):
        return not kept.get(name) and len(captured.get(name, ())) <= 1

    def private(name, of):
        """An aggregate built from a new object that is named nowhere else
        (declared beside it, so once for each time the aggregate is made),
        itself never copied, held by one task at most, and used only in
        place: what it reaches is reached through nothing else, so it is
        known the way a local handle is (6.9.8)."""
        box = decls[name]
        return (moved(of, box['at']) and confined(name) and box['forms'] <= IN_PLACE
                and not box.get('lambda'))

    def moved(of, at):
        """A new object whose handle is named once, here, beside its
        declaration: from here on this is its only holder."""
        d = decls.get(of)
        return (d is not None and d['named'] == 1 and d['at'] == at
                and (d['how'] == 'new' or (d['how'] == 'alias' and moved(d['of'], at))))

    def one_lock_each():
        """Is every cell that a lock of the program holds in that lock alone
        and named nowhere else (#3700)? Then two accesses that are each made
        under the lock of their object are ordered, whichever lock it is."""
        for s in _walk(prog.body):
            if s[0] == 'decl' and s[1] in ('mutexof', 'mutexh') and not moved(s[3], decls[s[2]]['at']):
                return False
            if s[0] == 'gstore':
                return False
        return True
    alone = one_lock_each()

    def same(a, b, named=True):
        # The same binding on both sides: the checker does not ask what
        # either does with it.
        if named and a.kind == b.kind and a.name is not None and a.name == b.name:
            return True
        if a.kind != b.kind or not (a.write or b.write):
            return False
        if a.lock is not None and b.lock is not None and a.lock[0] == b.lock[0] \
                and 'w' in (a.lock[1], b.lock[1]):
            return False
        if alone and a.lock is not None and b.lock is not None:
            return False
        if a.kind == 'var':
            return a.key == b.key
        if a.key is _UNKNOWN or b.key is _UNKNOWN:
            known = a if b.key is _UNKNOWN else b
            if known.key is _UNKNOWN:
                return True
            return not (known.free if known is a else known.own)
        return a.key[0] == b.key[0]

    def hand_over(gone, open_):
        """The thread that takes a sent handle may write the object beside
        every task still running, except through the handle it takes."""
        a = gone.accs[0]
        for inst in open_:
            for b in inst.accs:
                if b.via != a.via and same(a, b):
                    clash(a, b, 'sent while a task may run')
        open_.append(gone)

    def clash(a, b, what):
        raise _Stop(f'{what}: {a.form} at line {a.line} and {b.form} at line {b.line}')

    def own(name, who):
        """Does only the thread WHO (the outermost task it belongs to, None
        for the first thread) reach the object NAME was declared with?"""
        free = not kept.get(name) and captured.get(name, set()) <= {who}
        return free, free and name not in sent

    def access(s, env, who):
        """The abstract accesses of one access statement, and the task it
        leaves running, if any."""
        form, name, rw = s[1], s[2], s[3]
        if hides(form):
            # judged as a whole, before the walk: its closure's cell is no
            # `shared` object
            return [], None
        v = env[name]
        line = lines.get(id(s), 0)
        w = rw == 'w' or form in WRITE_ONLY
        if is_var_form(form):
            return [_Access('var', v[1], w, None, line, form)], None
        if form == 'slip':
            # the callee keeps a handle past the guard it took it from: the
            # guard rule rejects the callee, whoever calls it
            raise _Stop(f'a handle outlives its guard: slip at line {line}')
        if form == 'rguard' and w:
            raise _Stop(f'a write through a read guard: rguard at line {line}')
        if form == 'relock':
            # E0387, with or without the borrow checker
            raise _Stop(f'a lock taken while a guard of it is held: relock at line {line}')
        if form in ('locked', 'slip'):
            # A callee given a lock uses what the lock holds under its
            # guards. That orders it with the other users of the lock and
            # with nothing else: the object has no identity, since a handle
            # to it may be held outside the lock.
            return [_Access('cell', _UNKNOWN, True, (v[1], 'w'), line, form)], None
        if form == 'recvh' and name in new_only:
            # the only handle to a new object, held by a local that is
            # only reached through
            return [_Access('cell', (fresh(), True), w, None, line, form, None, (True, True))], None
        if form == 'recvh':
            return [_Access('cell', _UNKNOWN, w, None, line, form, via=v[1])], None
        if form == 'recvw':
            # a method of an interface value writes what its implementors
            # reach: some `Cell`
            return [_Access('cell', _UNKNOWN, True, None, line, form, via=v[1])], None
        if form in ('guard', 'gheld', 'wguard', 'rguard'):
            # a write through what a read guard hands out is ordered with
            # nothing
            lock = None if form == 'rguard' and w else (v[1], 'r' if form == 'rguard' else 'w')
            return [_Access('cell', _UNKNOWN, w, lock, line, form)], None
        if form == 'detach':
            # A handle to an object that can be written, given to a
            # function that hands it to a task: the task is not in view, so
            # no ordering of it can be shown.
            raise _Stop(f'given to a task by a callee: detach at line {line}')
        named = (name, v[1] if v[0] == 'cell' else None)
        if v[0] == 'cell':
            a = _Access('cell', v[1], w, None, line, form, named, own(v[2], who))
        else:
            a = _Access('cell', _UNKNOWN, w, None, line, form, named)
        a.place = place_of(s)
        return [a], None

    def walk(stmts, env, open_, me, paths, depth, turn):
        """Walks one thread. `me` is the task being walked (None for the
        first thread). Returns 'continue' when one was reached."""
        who = me.root if me is not None else None
        in_turn = 'turn' in turn

        def seen(a):
            for inst in open_:
                for b in inst.accs:
                    if same(a, b):
                        clash(a, b, 'used while a task may run')
            if me is not None:
                me.accs.append(a)
                if me.signal is not None and me.signal[2]:
                    # an access after the signal, unless to a `var` or to an
                    # object that only this task reaches
                    if a.free or a.kind == 'var':
                        me.late.append(a)
                    else:
                        me.signal[1] = False
                elif a.kind == 'var':
                    # a captured `var` is not the object the signal hands
                    # back: using it before the store leaves the shape as
                    # it is, and only an `await` ends the task's use of it
                    # (6.9.8)
                    me.late.append(a)
                elif a.form != 'direct' or a.place not in PLAIN_PLACES:
                    me.plain = False

        for s in stmts:
            k = s[0]
            if k == 'decl':
                how, name, of = s[1], s[2], s[3]
                if how == 'mutexof' and in_turn:
                    # A lock made by a turn of a parallel `for` holds a copy
                    # of the handle and touches nothing: a use of the binding
                    # (4) and an access of no object. What the turn does
                    # under it is compared (#1830).
                    v = env[of]
                    seen(_Access('cell', (fresh(), True), False, None, lines.get(id(s), 0),
                                 'locked up', (of, v[1]), (True, True)))
                elif how in ('holder', 'vholder', 'mutexof', 'mutexh', 'work'):
                    # a constructor is a function given the handle: it may
                    # write the object
                    v = env[of]
                    seen(_Access('cell', v[1], True, None, lines.get(id(s), 0), 'constructor',
                                 (of, v[1])))
                if how in ('element_alias', 'field_alias'):
                    # the aggregate is read through: a use of its binding
                    # (4), and an access of no object
                    seen(_Access('cell', (fresh(), True), False, None, lines.get(id(s), 0),
                                 'taken from', (of, None), (True, True)))
                if how == 'new' or (how == 'alias' and moved(of, decls[name]['at'])):
                    # one object per declaration; per turn when confined
                    env[name] = ('cell', (fresh() if confined(name) else id(s), confined(name)), name)
                elif how in ('holder', 'vholder', 'list') and private(name, of):
                    env[name] = ('cell', (fresh(), True), name)
                elif how == 'global':
                    env[name] = ('cell', (id(s), False), name)
                elif how == 'parcel':
                    env[name] = ('wrap',)
                elif how in ('field_alias', 'element_alias'):
                    env[name] = env[decls[of]['of']]
                elif how == 'alias':
                    env[name] = env[of]
                elif how in ('mutex', 'mutexof', 'mutexh', 'rwlock'):
                    # one lock for each time the declaration is reached: a
                    # lock declared in a loop orders the tasks of one turn
                    # and not those of two (#1405)
                    env[name] = ('lock', (id(s), turn),
                                 env[of][1] if how in ('mutexof', 'mutexh') else None)
                elif how in VAR_DECLS:
                    env[name] = ('var', fresh())
                elif how in ('flag', 'chan', 'hchan', 'wchan'):
                    env[name] = ('signal', name, turn)
                else:
                    env[name] = ('wrap',)
            elif k == 'acc':
                accs, child = access(s, env, who)
                for a in accs:
                    seen(a)
                if child:
                    for inst in open_:
                        for a in child.accs:
                            for b in inst.accs:
                                if same(a, b):
                                    clash(a, b, 'two tasks')
                    open_.append(child)
                    if me is not None:
                        me.unended = True
                        me.accs += child.accs
            elif k in ('spawn', 'spawnr'):
                inst = _Inst(s)
                inst.plain = True
                inst.turn = turn
                inst.root = me.root if me is not None else id(s)
                inner = []
                walk(s[2], dict(env), inner, inst, paths, 0, turn + ('task',))
                inst.unended = inst.unended or bool(inner)
                for old in open_:
                    for a in inst.accs:
                        for b in old.accs:
                            # two tasks of one spawn hold the same bindings
                            if same(a, b, old.stmt is not s):
                                clash(b, a, 'two tasks')
                for gone in inst.gone:      # handed on by the time anyone looks
                    hand_over(gone, open_)
                open_.append(inst)
                if s[1]:
                    env[s[1]] = ('task', inst)
                if me is not None:
                    me.accs += inst.accs    # what its task does, it may do meanwhile
                    me.gone += inst.gone
                    me.plain = False
            elif k == 'pfor':
                # Two turns, as two tasks of one spawn that the loop joins
                # (#1830): they hold the same bindings and are compared by
                # what each does (3). The loop ends what its turns did
                # themselves; a task a turn left running runs on.
                turns = []
                # every turn takes one outer lock first and holds it: the
                # turns are not beside each other
                serial = bool(s[1]) and s[1][0][0] == 'turnlock'
                for n in range(2):
                    inst = _Inst(s)
                    inst.plain = False
                    inst.turn = turn
                    inst.root = me.root if me is not None else id(s)
                    inner = []
                    mine = dict(env)
                    if len(s) > 2:
                        # an element of a list: some object of the type
                        mine[s[3]] = ('wrap',)
                    walk(s[1], mine, inner, inst, paths, 0, turn + (id(s), n, 'turn'))
                    inst.unended = inst.unended or bool(inner)
                    for old in open_:
                        if serial and old.stmt is s:
                            continue
                        for a in inst.accs:
                            for b in old.accs:
                                if same(a, b, old.stmt is not s):
                                    clash(b, a, 'two turns' if old.stmt is s else 'two tasks')
                    for gone in inst.gone:
                        hand_over(gone, open_)
                    open_.append(inst)
                    turns.append((inst, inner))
                    if me is not None:
                        me.accs += inst.accs
                        me.gone += inst.gone
                        me.plain = False
                for inst, inner in turns:
                    open_.remove(inst)
                    open_ += inner
                    if inner and me is not None:
                        me.unended = True
            elif k in ('await', 'awaitr'):
                inst = env[s[1]][1]
                if inst in open_ and not inst.unended:
                    open_.remove(inst)
                if inst.rest in open_ and not inst.unended:
                    open_.remove(inst.rest)
                if k == 'awaitr':
                    env[s[2]] = ('wrap',)
            elif k in ('set', 'send'):
                if me is not None:
                    sig = env[s[1]]
                    top = depth == 0 and sets.get(s[1]) == 1 and me.signal is None
                    # the followed shape: one store, a statement of the
                    # task's own body, the spawn in the block of the flag,
                    # only `h.f` before it
                    ok = top and me.plain and sig[2] == me.turn
                    me.signal = [sig[1], ok, True]
            elif k == 'sendn':
                if len(s) == 3:
                    reads, _ = access(s[2], env, who)
                    for read in reads:
                        seen(read)
                # A new object made in the send: the sender never reaches
                # it, so the send is an access of nothing. The task has
                # still handed a handle to another thread, and its `await`
                # ends no window.
                if me is not None and len(users.get(s[1], ())) > 1:
                    me.unended = True
                    me.plain = False
            elif k == 'sendh':
                # The handle is handed to whoever receives it: from here on
                # some other thread may use the object, ordered with nothing
                # the sender does next. A channel only one thread uses hands
                # it to nobody.
                if env[s[2]][0] != 'cell':
                    # An interface value: the handle in it is not seen, but
                    # the task that sends it has handed something on.
                    if me is not None and len(users.get(s[1], ())) > 1:
                        me.unended = True
                        me.plain = False
                elif len(users.get(s[1], ())) > 1:
                    gone = _Inst(s)
                    v = env[s[2]]
                    gone.accs = [_Access('cell', v[1], True, None, lines.get(id(s), 0), 'sent',
                                         (s[2], v[1]), (own(v[2], who)[0],) * 2, env[s[1]][1])]
                    gone.unended = True
                    hand_over(gone, open_)
                    if me is not None:
                        # to the code around the task it is a handle that
                        # was sent, whoever held it
                        far = _Inst(s)
                        far.accs = [_Access('cell', v[1], True, None, lines.get(id(s), 0), 'sent',
                                            (s[2], v[1]), (False, False), env[s[1]][1])]
                        far.unended = True
                        me.unended = True
                        me.gone.append(far)
                        me.plain = False
            elif k in ('wait', 'recv'):
                sig = env[s[1]]
                for inst in list(open_):
                    if inst.signal and inst.signal[0] == sig[1] and inst.signal[1] \
                            and not inst.unended:
                        open_.remove(inst)
                        if inst.late:
                            # what it does after the signal is not over
                            inst.rest = _Inst(inst.stmt)
                            inst.rest.accs = inst.late
                            open_.append(inst.rest)
            elif k == 'loop':
                for n in range(3):
                    r = walk(s[1], dict(env), open_, me, paths, depth + 1, turn + (id(s), n))
            elif k == 'if0':
                if paths.choose():
                    r = walk(s[1], dict(env), open_, me, paths, depth + 1, turn)
                    if r == 'continue':
                        return r
            elif k == 'continue':
                return 'continue'
        return None

    paths = _Paths()
    while True:
        try:
            walk(prog.body, {}, [], None, paths, 0, ())
        except _Stop as e:
            return 'reject', str(e)
        if not paths.more():
            return 'accept', ''
