#!/usr/bin/env python3
"""The thread rule (B7) against its reference model (#1211,
tests/fuzz/thread_model.py).

    thread_fuzz.py run IRONC OUTDIR FIRST COUNT [-jN] [--reduce] [--handles] [--closures] [--globals] [--blocks] [--values] [--unfollowed] [--promised] [--deep] [--objects] [--lent] [--receivers] [--takes] [--places] [--parallel] [--elements] [--twins] [--second] [--views] [--turns] [--owned] [--pointers] [--boxed] [--hidden] [--joined]
    thread_fuzz.py suite IRONC OUTDIR [--part K/N]
                                             fixed seeds and the stored cases; with --part,
                                             part K of them (0 the stored cases, 1 to N the
                                             seeds of SUITE, at most PART_SEEDS each)
    thread_fuzz.py parts [N]                 list the parts; fails unless there are N
    thread_fuzz.py show SEED [--handles] [--closures] [--globals] [--blocks] [--values] [--unfollowed] [--promised] [--deep] [--objects] [--lent] [--receivers] [--takes] [--places] [--parallel] [--elements] [--twins] [--second] [--views] [--turns] [--owned] [--pointers] [--boxed] [--hidden] [--joined] [--single]
                                             print the program of a seed
    thread_fuzz.py cases IRONC OUTDIR        the stored cases only

With `--handles` every lock, channel and flag of a program is made behind a
`shared` handle and tasks capture the handle (#1405): the same trees, the
same races and the same documented verdict. `suite` and `cases` run both
writings.

With `--closures` every program also holds a value that hides state
(#1467): an object whose `func` field is a closure that writes a `var` it
captured, used as it is or inside a `func` value, a list, an optional, a
tuple, an enum payload, a generic object or an interface value, and
crossing to another thread by a task's capture, a task's result, a
channel, a lock (`Mutex`, `RWLock`, or the lock field of a `shared`
object, #1419), a parallel `for`, a global or a callee that starts a
task, or staying where it is.
The trees without it are the ones of the same seed. `suite` runs it in
both writings.

With `--globals` every program also declares globals (#1722): `shared
Cell`s, an `Int`, a `Mutex` that holds a `shared Cell`, used by name and
through functions, by tasks and by the first thread. They are declared by
destructuring (`val (a, b) = (shared Cell(0), 1)`); the same program with
one declaration for each global (`show --single`) is checked too, and the
two must get the same answer (SPLIT below). The trees without them are
the ones of the same seed. `suite` runs it in both writings.

With `--blocks` (which implies `--globals`) some uses of the cell globals
are made by code no call names (#1755, #1756): a `drop` block where a value
ends, a `copy` block where one is copied, an `init`, a function that ends
such a value, and a function given by name to a callee, declared after the
function that names it. Who touches the global, and when, is what it was,
so the races and the documented verdict are those of the `--globals`
program. Drawn from a stream of its own. `suite` runs it in both writings.

With `--values` (which implies `--globals`) some uses of the cell globals
are made through a function value (#1763): a `val` bound to a function or
to a lambda that calls it, in the task or before it, called by its name or
given to a function that calls what it is given, and the function given by
name. Who touches the global, and when, is what it was. Drawn from a
stream of its own. `suite` runs it in both writings.

With `--unfollowed` (which implies `--globals`) some uses of the cell
globals are made through a function value that the code which runs it
cannot follow (#1763): an element of a list of functions, a field, a
global, the result of a call, a `var`, an argument of a function that
calls what it is given, a function that calls a global holding the
function, and the parameter of a lambda. The holder is made at the start
of `main` or is a global, so no task names the function. A task that
makes such a use is rejected whatever the function does; the first thread
may. Some writes of a lock global under its guard are made through a
field declared `threadsafe func`, which a task may call, or plain `func`,
which it may not; when the lock holds an object another binding names,
the call counts as a use of that object under the lock, as the call by
name does (#1318). Who touches what, and when, is what it was. Drawn from a stream
of its own. `suite` runs it in both writings.

With `--promised` (which implies `--globals`) some uses of the cell
globals are made through a `threadsafe func` (#2175): the function that
does it, a lambda that calls it or a `val` bound to it, stored in a list,
a field, a global or a declared `val`, or given to a function that calls
what it is given. The promise covers what the function does, so the
program is rejected where the value is made when the function writes a
cell global or reads one that is written, whichever thread runs it; a
task may call one that only reads a global nobody writes. Who touches
what, and when, is what it was. Drawn from a stream of its own. `suite`
runs it in both writings.

With `--deep` (which implies `--blocks`) the value whose block uses the
global is written 18 lists down, and a use of a global by name also ends a
list as deep of an object with no block (#1622): the blocks a value runs
are read from its type however deep it is nested, and a type that names no
block runs none. The same trees as `--blocks`, the same races and the same
documented verdict; the checker must answer each seed as it answers the
`--blocks` program. `suite` runs it in both writings.

With `--takes` (#1473) the object a program shares has a field `tag: Tag?`
that owns memory, and every write of the object made directly, through a
field or an element or a global is written `eat_tag(<place>.tag.take())`:
a take of an optional place, which the checker must answer as the store
`<place>.tag = null`. The same trees, the same races and the same
documented verdict as the writing without it; goes with any other flag.
`suite` runs it plain and with `--closures`. A few programs come back
`strict` that are `ok` without it: a task that writes and then sets a flag
the starter waits for is followed only when the write stores an integer
literal, and the checker answers the take as it answers `= null` there.

With `--lent` (#2410, with `--objects`) the object a `var` holds is kept
in a list or a map of one entry and reached as what `get` lends of it:
`v.get(0)` of a map or a list, `v.get_unchecked(0)` of a list. The object
holds a part that is never copied, so the collection lends it where it is
kept, and a method that changes it changes the collection: the checker
must answer each access as the access of the `var` it was. The same
trees, the same races and the same documented verdict as `--objects`;
a setting of the whole run, as `--takes` is. With `--turns` the `var`
globals the turns use through functions hold a list of one such object,
and the book global a map of one, changed the same way. `suite` runs it
plain, with `--closures`, with `--parallel`, with `--turns` and in a
default build.
With `--elements` as well, the lists whose elements the turns of a
parallel `for` use hold such objects, and each element is reached through
`get`: the turn's own is `xs.get(q)`. With `--mapped` too (#2575) each of
those lists is the value of a map, `xs.get(0).get(q)`; the trees and the
documented verdicts are the ones without it.

With `--receivers` (#2453) every cell is a map behind a `shared` handle,
written by `put` and read by `get_or`, and the globals that are cells are
such maps, interface values and StringBuilders, changed and read by their
methods: what changes the object is a call, which the rule must know to be
one. The same trees, the same races and the same documented verdict; a
setting of the whole run, as `--takes` is. `suite` runs it plain, with
`--globals`, with `--parallel`, with `--turns` and in a default build.

With `--objects` every `var` of a program holds an object, or an
interface value, instead of an `Int` (#1829), and is written and read the
way an object is: a method (`readonly` to read), a method of a part of it,
the method named through its type, a function given it, or a field. A
program with no `var` gets one. A use is the access of the `var` it was.
Drawn from a stream of its own; goes with any other flag. `suite` runs it
plain, with `--handles` and with `--closures`.

With `--places` some accesses of a cell, by its handle, a field or a list
element, are written one step further in or as something other than an
assignment (#2168): a field of a part the cell holds by value, an element
of a list it holds, any of them given to a `var` parameter, a method of
the part called on it or named through its type, a method that changes
the list. The access is the one it was. Drawn from a stream of its own;
goes with any other flag. `suite` runs it plain and with `--handles`.

With `--parallel` every program also runs parallel `for` loops (#1830):
the turns of a loop are two threads that run the same body, so a body that
writes what the outer block declared races with itself. A turn uses an
outer object by its method, by a function given it, through an alias, a
field, an element or the loop variable of a list of handles, under a lock
of the outer block or one of its own, in a task it starts and awaits or
leaves running, in a closure or in a parallel `for` of its own; or it
uses only what it declares. Drawn from a stream of its own, so the trees
without it are the ones of the same seed. `suite` runs it plain and with
`--handles`.

With `--elements` (#2215) the turns of the parallel `for` loops over a
range write their own element of a list (`xs[q]`, `q` the loop variable)
and use the list, another list, or a list in a `shared` object through a
second binding, in the ways that are the turn's own element or `len()`
and in the ways that reach another turn's element; one more loop is
added, so the writing goes with `--parallel` or stands alone. A setting
of the whole run, drawn from a stream of its own. `suite` runs it plain,
with `--parallel` and with `--handles --parallel`.

With `--twins` (#2305, which implies `--elements`) every plain list is
the field of an object of its own, and a parallel `for` of `main` whose
body only uses those lists is written in a function that `main` calls
with the list its turns write given under two names: the receiver and an
argument, the list and the object that holds it, in a method, a function
or a method that hands both on. The function reads through either name.
The tree is the one of `--elements`: the run, its races and the
documented verdict are those of the same seed without the flag. `suite`
runs it plain, with `--parallel` and with `--default --parallel`.

With `--second` (#2429, which implies `--twins`) the object that holds a
list is made behind a `shared` handle, and the function is given another
handle to it: a binding of the first, a copy, a `var` assigned it, an
element of a list, or a closure's parameter. `suite` runs it with
`--default --parallel`: the checked modes refuse any handle a function
gives to a task, whatever the turns do.

With `--views` (#2323) some of what a turn does with a list of `--elements`
is done through a view: a writable view (`view_mut()`) used to write
element 0, the turn's own element or only to read, bound to a `val` or
given to a function; room made with `spare()` and added with `commit()`;
a read-only view of the turn's own element. The lists and loops are those
of `--elements`, which it implies. A setting of the whole run, drawn from
a stream of its own. `suite` runs it plain, with `--parallel` and, with no
marker, with `--default --parallel`.

With `--pointers` (#2329) one or two parallel `for` loops more are
written over lists that a turn can reach under a
second name made before the loop: a list in an object and a checked
pointer to the object (`val far1: *Slots = shelf1`), held in a local or in
a field of an object; and the rows of a list of lists with the variable of
a plain `for` over it around the loop (`for row1 in grid1`), which is a
row in place. A turn writes its own element of the list or not, and reads
through the second name in every way of `--elements`. A loop that names a
pointer is rejected whatever it does; the loop variable is held to the
rule of the own element. A setting of the whole run, drawn from a stream
of its own; goes with any other flag. `suite` runs it plain, with
`--parallel` and with `--handles --parallel --elements`.

With `--made` a new cell is made by a function (`Maker.cell(0)`, a
`static func` named through its type, or `make_cell(0)`) where the other
writings say `shared Cell(0)` (#2214). With `--wrapped` every parallel
`for` is written in a lambda that is called at once or in a task that is
awaited at once (#2301). Neither changes the tree: the run, its races and
the documented verdict are those of the same seed without the flag.
`suite` runs `--made` plain and with `--parallel`, and `--wrapped` with
`--parallel`.

With `--joined` (#1840) the two functions a program gives a handle to, the
one that writes the object and the one that reads it, do so in a task they
wait for before they return. For the caller that is the same call: the same
trees, the same races and the same documented verdict as the writing
without it. Goes with any other flag. `suite` runs it plain, with
`--handles`, with `--parallel` and in a default build.

With `--started` (#2353) every task with no handle is started through a
lambda: one bound to a `val` and called at once, handed by that name to a
function that calls it, written as the argument of that function, or
called by a second lambda. The lambda has returned when the next
statement runs and the task has not, so the run and its races are those
of the same seed without the flag. The documented verdict differs in two
ways: a lambda handed to a function may run more than once, so its task
is one started in a loop; and with a lambda between a local and the task
that names it, what the local reaches is not private to it. `suite` runs
it plain, with `--handles`, `--closures`, `--objects` and `--parallel`,
and with `--wrapped --parallel`.

With `--turns` (#2325) the program declares globals that the turns of its
parallel `for` loops use through functions: a `var` that holds an `Int`,
a `shared Cell`, a list of `Int`, an object that holds a `Map` and a lock. A turn writes or reads one by
a function, a function that calls it, a function value it binds or hands
on, a `drop` block, or by name; under the lock, taken by the function or
by the turn; and it writes its own element of the list, or another one,
beside a function that reads the list. One more loop is added that uses
nothing else, a task of a turn may make the use, and so may the first
thread and the other tasks. Drawn from a stream of its own; the trees
without it are the ones of the same seed. It goes with `--parallel`, and
`suite` runs it marked, with `--default` and with `--default --wrapped`;
with `--default` the result is one more:

  NARROW    a build with no marker rejects (`E0380`) a program whose turns
            do not race and that the rule of such a build (manual 6.9.8)
            accepts. Always a failure.

With `--renamed` beside it (#3788) one global is always a `shared Cell`,
used more than the others, and the function that writes it does so under
another name: a local, a function it gives the handle to, a returned handle,
a field, a method, a weak handle, an object made around it, an element of a
list that no turn chooses (#3794), one that a function gives for an index
that is the same in every turn, a part of what a call made (#3806). What the
program does, and so the verdict, is that of the write by name.

With `--owned` (#3284) a list global is declared whose elements the turns
of a parallel `for` each write their own of, in `main` or in a function,
beside one or more other uses of the list: by the turns, by a task that
may run at the same time, by the first thread; by name, through a
function, and through a parameter the list is lent for, which a task of
the function may read under that name. `suite` runs it plain, with
`--turns --parallel` and with `--wrapped --parallel`.

With `--default` the program is checked as a build without the checker
does: `main` has no `//iron:borrow` and the check is `ironc check
--borrow-check=off` (#2216). Such a build compares the turns of a parallel `for` and reports
`E0208`; the other thread checks are those of the checked modes. So only
a race between two turns of one loop counts (a task a turn starts is in
the turn): accepted with one is `MISSED`, except where only a check of
the checked modes finds it (`gap`: a function given a lock that keeps the
handle past the guard, a captured value whose type hides what it holds,
and with `--turns` a loop whose turns a lock could order),
and a rejection is `ok` when the turns race or the documented rule
rejects the marked program. `suite` runs it with `--parallel`, plain,
with `--handles` and with `--wrapped`.

With `--boxed` every lock that is made around a cell, or around an object
that holds one, is the field of an object behind a `shared` handle (#3700),
and a function that is given the lock is given that handle, or a guard of
the lock. The trees, the races and the documented verdict are those of the
program without it. `suite` runs it plain and with `--objects`. With
`--hidden` the function is given a `threadsafe func` that captured the
handle instead, in place, by a `val` or in a field (#3702).

Each program is generated as a tree, written as Iron, and checked with
`ironc check --borrow-check`. The model runs the tree and lists its data
races (happens-before, manual 7.5.2). The results:

  ok        accepted and race-free, or rejected (E0379/E0380, or E0387
            for a lock taken twice) and racy
  MISSED    accepted with a race: a hole in the rule. Always a failure.
  gap       accepted with a race the documented rule accepts too: a gap
            the manual lists (6.9.12). Counted.
  strict    rejected without a race, where the model's statement of the
            documented rule (`verdict`) accepts: the checker rejects more
            than the rule says. Listed.
  loose     accepted, race-free in this run, and rejected by the documented
            rule: the checker follows more than the manual says, or the
            run did not show the race. A failure in `suite`.
  other     the program does not check for another reason (a generator
            fault); a failure in `suite` when it is more than a few.
  ELIDE     the check with the unreached standard library bodies left out
            (the default) differs from the whole one. Always a failure.
  SPLIT     a program whose globals are declared by destructuring is not
            answered as the same program with one declaration for each
            global. Always a failure.
"""
import os
import random
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import thread_model as tm  # noqa: E402

# ------------------------------------------------------------- generator

VIEWS = {
    # wrapper kind -> the ways to reach the cell through it
    'cell': ['direct', 'method', 'touch', 'look'],
    'alias': ['direct', 'method', 'look'],
    'holder': ['field', 'fmethod', 'hmethod', 'field', 'fmethod', 'hmethod', 'take'],
    'vholder': ['field', 'fmethod', 'hmethod', 'field', 'fmethod', 'hmethod', 'take'],
    'list': ['elem'],
    'tuple': ['tuple'],
    'weak': ['weak'],
    'mutexof': ['guard', 'guard', 'locked', 'locked', 'slip', 'slip', 'relock'],
    'mutexh': ['gheld'],
    'mutex': ['guard', 'guard', 'locked', 'locked', 'slip', 'slip', 'relock'],
    'rwlock': ['rguard', 'rguard', 'wguard'],
    'var': ['var'],
}


class Gen:
    def __init__(self, seed):
        self.rng = random.Random(seed)
        self.n = 0
        self.tags = set()

    def name(self, stem):
        self.n += 1
        return f'{stem}{self.n}'

    def chance(self, p):
        return self.rng.random() < p

    def pick(self, xs):
        return self.rng.choice(xs)

    # -- what the program shares
    def setup(self):
        """Declarations of the outer block, and the views of each target:
        target -> [(kind, name)]."""
        r = self.rng
        body, views = [], {}
        c = self.name('cell')
        body.append(('decl', 'new', c, None))
        views['a'] = [('cell', c)]
        for kind in ('alias', 'holder', 'vholder', 'list', 'tuple', 'weak', 'mutexof', 'mutexh'):
            if self.chance(0.22):
                w = self.name(kind)
                body.append(('decl', kind, w, c))
                views['a'].append((kind, w))
        if self.chance(0.3):
            c2 = self.name('other')
            body.append(('decl', 'new', c2, None))
            views['b'] = [('cell', c2)]
            if self.chance(0.3):
                w = self.name('holder')
                body.append(('decl', 'holder', w, c2))
                views['b'].append(('holder', w))
        if self.chance(0.2):
            m = self.name('lock')
            body.append(('decl', 'mutex', m, None))
            views['m'] = [('mutex', m)]
        if self.chance(0.12):
            m = self.name('gate')
            body.append(('decl', 'rwlock', m, None))
            views.setdefault('m', []).append(('rwlock', m))
        if self.chance(0.25):
            v = self.name('count')
            body.append(('decl', 'var', v, None))
            views['v'] = [('var', v)]
        r.shuffle(views['a'])
        return body, views

    def access(self, views, target=None, rw=None):
        target = target or self.pick(sorted(views))
        kind, name = self.pick(views[target])
        form = self.pick(VIEWS[kind])
        if form == 'detach' or form in tm.WRITE_ONLY:
            rw = 'w'
        if form == 'look':
            rw = 'r'
        rw = rw or self.pick('rww')
        self.tags.add(form)
        return ('acc', form, name, rw)

    def task_body(self, views, depth, signal=None):
        """Statements of a task: accesses, at most one signal, at most one
        task of its own."""
        r = self.rng
        out = [self.access(views) for _ in range(r.randint(1, 2))]
        if depth < 2 and self.chance(0.18):
            inner = [self.access(views)]
            how = self.pick(['awaited', 'named', 'bare'])
            self.tags.add('child_' + how)
            h = self.name('child') if how != 'bare' else None
            out.insert(r.randint(0, len(out)), ('spawn', h, inner))
            if how == 'awaited':
                out.append(('await', h))
        if self.chance(0.08):
            kind, name = views['a'][0] if views['a'][0][0] == 'cell' else ('cell', None)
            cells = [n for k, n in views['a'] if k in ('cell', 'alias')]
            if cells:
                self.tags.add('detach')
                out.append(('acc', 'detach', self.pick(cells), 'w'))
        if signal:
            at = r.randint(1, len(out))
            out.insert(at, signal)
            if self.chance(0.35):
                self.tags.add('after_signal')
                out.append(self.access(views))
        return out

    # -- shapes
    def straight(self):
        r = self.rng
        body, views = self.setup()
        how = self.pick(['await', 'await', 'flag_while', 'flag_break', 'chan', 'none', 'late'])
        self.tags.add('wait_' + how)
        signal = None
        if how.startswith('flag'):
            f = self.name('flag')
            body.append(('decl', 'flag', f, None))
            signal = ('set', f)
        elif how == 'chan':
            f = self.name('done')
            body.append(('decl', 'chan', f, None))
            signal = ('send', f)
        t = self.name('task') if how != 'none' or self.chance(0.5) else None
        body.append(('spawn', t, self.task_body(views, 0, signal)))
        if self.chance(0.3):
            body.append(self.access(views))
        if how == 'await':
            body.append(('await', t))
        elif how == 'flag_while':
            body.append(('wait', signal[1], 'while'))
        elif how == 'flag_break':
            body.append(('wait', signal[1], 'break'))
        elif how == 'chan':
            body.append(('recv', signal[1]))
        for _ in range(r.randint(1, 2)):
            body.append(self.access(views))
        if t and how != 'await' and self.chance(0.8):
            body.append(('await', t))
        return body

    def two_tasks(self):
        r = self.rng
        body, views = self.setup()
        t1, t2 = self.name('task'), self.name('task')
        body.append(('spawn', t1, self.task_body(views, 1)))
        if self.chance(0.4):
            body.append(('await', t1))
            t1 = None
        body.append(('spawn', t2, self.task_body(views, 1)))
        rest = [('await', t) for t in (t1, t2) if t]
        r.shuffle(rest)
        if self.chance(0.4):
            rest.insert(r.randint(0, len(rest)), self.access(views))
        body += rest
        body.append(self.access(views))
        return body

    def loop(self):
        r = self.rng
        body, views = self.setup()
        inner = []
        local = dict(views)
        how = self.pick(['outer', 'alias', 'new', 'holder', 'newholder'])
        self.tags.add('turn_' + how)
        if how == 'alias':
            a = self.name('again')
            inner.append(('decl', 'alias', a, views['a'][0][1] if views['a'][0][0] == 'cell'
                          else [n for k, n in views['a'] if k == 'cell'][0]))
            local = {'a': [('alias', a)]}
        elif how == 'new':
            a = self.name('fresh')
            inner.append(('decl', 'new', a, None))
            local = {'a': [('cell', a)]}
        elif how in ('holder', 'newholder'):
            cell = [n for k, n in views['a'] if k == 'cell'][0]
            if how == 'newholder':
                cell = self.name('fresh')
                inner.append(('decl', 'new', cell, None))
            a = self.name('holder')
            inner.append(('decl', 'holder', a, cell))
            local = {'a': [('holder', a)]}
        t = self.name('task') if self.chance(0.75) else None
        inner.append(('spawn', t, self.task_body(local, 1)))
        if t:
            if self.chance(0.35):
                self.tags.add('skip_await')
                inner.append(('if0', [('continue',)]))
            if self.chance(0.85):
                inner.append(('await', t))
        if self.chance(0.25):
            inner.append(self.access(local))
        body.append(('loop', inner))
        if self.chance(0.7):
            body.append(self.access(views))
        return body

    def handoff(self):
        """A handle sent to a task on a channel."""
        body, views = self.setup()
        cells = [n for k, n in views['a'] if k == 'cell']
        pipe = self.name('pipe')
        body.append(('decl', 'hchan', pipe, None))
        r = self.name('receiver')
        hidden = self.chance(0.4)
        if hidden:
            # the receiver is a task of a callee: nothing in view joins it
            self.tags.add('hidden_receiver')
            body.append(('drain', pipe))
        else:
            body.append(('spawn', r, [('acc', 'recvh', pipe, self.pick('rww'))]))
        send = [('sendh', pipe, cells[0])]
        if self.chance(0.4):
            send.insert(0, self.access(views))
        if self.chance(0.4):
            self.tags.add('after_send')
            send.append(self.access(views))
        if self.chance(0.5):
            self.tags.add('task_sends')
            t = self.name('sender')
            body.append(('spawn', t, send))
            body.append(('await', t))
        else:
            body += send
        if hidden:
            body.append(self.access(views))
        elif self.chance(0.5):
            body.append(self.access(views))
            body.append(('await', r))
        else:
            body.append(('await', r))
            body.append(self.access(views))
        return body

    def program(self):
        shape = self.pick(['straight', 'straight', 'straight', 'two_tasks', 'two_tasks', 'loop',
                           'loop', 'handoff'])
        self.tags.add(shape)
        return tm.Prog(getattr(self, shape)(), shape)


def results_channel(prog, seed):
    """One program in seven gets a channel of new objects (#1408): each task
    started in the outer block or in one loop sends `shared Cell(0)` on it
    as its last statement, and the first thread takes one and writes it.
    Drawn from a stream of its own, so the other programs of a seed stay
    what they were."""
    r = random.Random(seed * 7919 + 1408)
    if r.random() >= 1 / 7:
        return False
    out = 'results'
    sends = [0]

    def walk(stmts, depth):
        res = []
        for s in stmts:
            if s[0] == 'spawn' and depth <= 1:
                sends[0] += 1
                s = ('spawn', s[1], list(s[2]) + [('sendn', out)])
            elif s[0] == 'loop':
                s = ('loop', walk(s[1], depth + 1))
            elif s[0] == 'if0':
                s = ('if0', walk(s[1], depth))
            res.append(s)
        return res

    body = walk(prog.body, 0)
    if not sends[0]:
        return False
    def spawns(s):
        return s[0] == 'spawn' or (s[0] in ('loop', 'if0') and any(spawns(x) for x in s[1]))

    # after a statement that starts a sender, so that the `recv` returns
    last = max(i for i, s in enumerate(body) if spawns(s)) + 1
    # (a task of the hand-off shape first waits for what comes later)
    at = len(body) if prog.note == 'handoff' else r.choice([len(body), last])
    body.insert(at, ('acc', 'recvh', out, r.choice('rww')))
    prog.body = [('decl', 'hchan', out, None)] + sends_made_from_reads(body, seed)
    return True


def sends_made_from_reads(body, seed):
    """Some of the new objects are made from a field the sender reads
    (`results.send(shared Cell(cell1.v))`), and the first thread sends one
    too, beside the tasks that may run (#1505): the send is no access, what
    it reads is. Drawn from a stream of its own, so the programs without
    them stay what they were. At most three sends: the channel holds four."""
    r = random.Random(seed * 7919 + 1505)
    cells = [s[2] for s in body if s[0] == 'decl' and s[1] == 'new']

    def made(s):
        if cells and r.random() < 0.35:
            return ('sendn', s[1], ('acc', 'direct', r.choice(cells), 'r'))
        return s

    def walk(stmts):
        res = []
        for s in stmts:
            if s[0] == 'sendn':
                s = made(s)
            elif s[0] == 'spawn':
                s = ('spawn', s[1], walk(s[2]))
            elif s[0] in ('loop', 'if0'):
                s = (s[0], walk(s[1])) + tuple(s[2:])
            res.append(s)
        return res

    body = walk(body)
    if r.random() < 0.3:
        first = max(i for i, s in enumerate(body) if s[0] == 'decl') + 1
        body.insert(r.randint(first, len(body)), made(('sendn', 'results')))
    return body


def hidden_values(prog, seed):
    """The third writing (`--closures`, #1467): a value that hides state is
    added to the program, a `Counter` whose closure writes a `var` it
    captured, held as it is or inside another value, and crossing to
    another thread in one of the ways a value can, or in none. Drawn from a
    stream of its own. Returns the tags of what was added."""
    r = random.Random(seed * 104729 + 1467)
    wrap = r.choice(sorted(tm.KW))
    how = r.choice(['capture', 'capture', 'channel', 'mutex', 'result', 'callee', 'local',
                    'local_channel', 'local_mutex', 'parallel_for', 'global', 'rwlock',
                    'lock_field'])
    body = list(prog.body)
    head = [('decl', 'counter', 'kc', None), ('decl', 'kw:' + wrap, 'kv', 'kc')]
    call = ('acc', 'k:' + wrap, 'kv', 'w')
    own = ('acc', 'k:obj', 'kc', 'w')

    def inject(stmts, what, chance, done):
        """WHAT added to the body of spawns, each with CHANCE."""
        res = []
        for s in stmts:
            if s[0] == 'spawn' and r.random() < chance:
                inner = list(s[2])
                inner.insert(r.randrange(len(inner) + 1), what)
                s = ('spawn', s[1], inner)
                done[0] += 1
            elif s[0] == 'spawn':
                s = ('spawn', s[1], inject(s[2], what, chance, done))
            elif s[0] in ('loop', 'if0'):
                s = (s[0], inject(s[1], what, chance, done)) + tuple(s[2:])
            res.append(s)
        return res

    def into_tasks(what):
        nonlocal body
        done = [0]
        body = inject(body, what, 0.5, done)
        if not done[0]:
            body = inject(body, what, 1.0, done)
        if not done[0]:
            at = r.randrange(len(body) + 1)
            body[at:at] = [('spawn', 'kt', [what])] + ([('await', 'kt')] if r.random() < 0.5 else [])

    def by_first_thread(*choices):
        if r.random() < 0.75:
            body.insert(r.randrange(len(body) + 1), r.choice(choices))

    if how == 'capture':
        into_tasks(call)
        by_first_thread(call, own)
    elif how == 'mutex':
        head.append(('decl', 'cmutex:' + wrap, 'km', 'kc'))
        guarded = ('acc', 'kguard:' + wrap, 'km', 'w')
        into_tasks(guarded)
        by_first_thread(own, own, guarded)
    elif how == 'channel':
        # the receiver is a task of the outer block: it runs once, and the
        # value is in the channel before it starts
        head += [('decl', 'cchan:' + wrap, 'kch', None), ('sendk', 'kch', 'kc', wrap)]
        taken = ('acc', 'krecv:' + wrap, 'kch', 'w')
        tops = [i for i, s in enumerate(body) if s[0] == 'spawn']
        if tops:
            i = r.choice(tops)
            inner = list(body[i][2])
            inner.insert(r.randrange(len(inner) + 1), taken)
            body[i] = ('spawn', body[i][1], inner)
        else:
            at = r.randrange(len(body) + 1)
            body[at:at] = [('spawn', 'kt', [taken])] + ([('await', 'kt')] if r.random() < 0.5 else [])
        by_first_thread(call, own)
    elif how == 'result':
        inner = [('decl', 'counter', 'kr', None), ('acc', 'k:obj', 'kr', 'w')]
        if r.random() < 0.5:
            # a task nobody awaits keeps the counter the result is
            inner.append(('spawn', None, [('acc', 'k:obj', 'kr', 'w')]))
        made = [('spawnr', 'kt', inner, 'kr'), ('awaitr', 'kt', 'kg'), ('acc', 'k:obj', 'kg', 'w')]
        if r.random() < 0.3:
            made += [('spawn', 'ku', [('acc', 'k:obj', 'kg', 'w')]), ('acc', 'k:obj', 'kg', 'w'),
                     ('await', 'ku')]
        at = r.randrange(len(body) + 1)
        body[at:at] = made
    elif how == 'parallel_for':
        body.insert(r.randrange(len(body) + 1), ('pfor', [call]))
        by_first_thread(call, own)
    elif how == 'global':
        hit = ('acc', 'kglobal', None, 'w')
        into_tasks(hit)
        by_first_thread(hit)
    elif how in ('rwlock', 'lock_field'):
        # a read guard orders nothing between readers; a `shared` object
        # with a lock field is the lock under one more name (#1419)
        decl, form = ('crwlock:', 'krguard:') if how == 'rwlock' else ('cvault:', 'kvault:')
        head.append(('decl', decl + wrap, 'kl', 'kc'))
        guarded = ('acc', form + wrap, 'kl', 'w')
        into_tasks(guarded)
        by_first_thread(own, own, guarded)
    elif how == 'callee':
        body.insert(r.randrange(len(body) + 1), ('acc', 'kdetach', 'kc', 'w'))
        by_first_thread(call, own)
    elif how == 'local_channel':
        head += [('decl', 'cchan:' + wrap, 'kch', None), ('sendk', 'kch', 'kc', wrap),
                 ('acc', 'krecv:' + wrap, 'kch', 'w')]
        by_first_thread(call, own)
    elif how == 'local_mutex':
        head.append(('decl', 'cmutex:' + wrap, 'km', 'kc'))
        body.insert(r.randrange(len(body) + 1), ('acc', 'kguard:' + wrap, 'km', 'w'))
        by_first_thread(own)
    else:
        for _ in range(2):
            body.insert(r.randrange(len(body) + 1), r.choice([call, own]))
    prog.body = head + body
    return {'closure_' + how, 'held_' + wrap}


def global_values(prog, seed):
    """The fourth writing (`--globals`, #1722): globals are added to the
    program, declared in groups (a group of several is one destructuring
    declaration), and uses of each by tasks and by the first thread, by
    name and through functions. A lock global may be given an object the
    first thread keeps a handle to (#1318). Drawn from a stream of its own.
    Returns the tags of what was added."""
    r = random.Random(seed * 2750159 + 1722)
    body = list(prog.body)
    globs = [(f'gc{i + 1}', 'cell') for i in range(r.choice([1, 2, 2, 3]))]
    if r.random() < 0.6:
        globs.append(('gn1', 'int'))
    if r.random() < 0.5:
        globs.append(('gl1', 'lock'))
        if r.random() < 0.3:
            globs.append(('gl2', 'lock'))
    if len(globs) < 2:
        globs.append(('gn1', 'int'))
    r.shuffle(globs)
    groups, i = [], 0
    while i < len(globs):
        n = r.choice([2, 2, 3] if not groups else [1, 2, 3])
        groups.append(globs[i:i + n])
        i += n

    def inject(stmts, what, chance, done):
        res = []
        for s in stmts:
            if s[0] == 'spawn' and r.random() < chance:
                inner = list(s[2])
                inner.insert(r.randrange(len(inner) + 1), what)
                s = ('spawn', s[1], inner)
                done[0] += 1
            elif s[0] == 'spawn':
                s = ('spawn', s[1], inject(s[2], what, chance, done))
            elif s[0] in ('loop', 'if0'):
                s = (s[0], inject(s[1], what, chance, done)) + tuple(s[2:])
            res.append(s)
        return res

    def into_tasks(what):
        nonlocal body
        done = [0]
        body = inject(body, what, 0.5, done)
        if not done[0]:
            body = inject(body, what, 1.0, done)
        if not done[0]:
            at = r.randrange(len(body) + 1)
            body[at:at] = [('spawn', 'gt', [what])] + ([('await', 'gt')] if r.random() < 0.5 else [])

    def by_first_thread(what):
        # after the declarations of the first thread, where a `gstore` is
        first = max([i for i, s in enumerate(body) if s[0] in ('decl', 'gstore')] + [-1]) + 1
        body.insert(r.randint(first, len(body)), what)

    forms = {'cell': ['g:direct', 'g:method', 'g:fn', 'g:fn', 'g:fn2'],
             'int': ['g:int', 'g:intfn'],
             'lock': ['g:guard', 'g:lockfn', 'g:lockfn']}
    tags = {'globals'}
    stored = []
    for name, kind in globs:
        if kind == 'lock' and r.random() < 0.6:
            stored.append(name)
        for _ in range(r.choice([1, 2, 2, 3])):
            form = r.choice(forms[kind])
            rw = 'r' if kind == 'int' else 'w' if form == 'g:lockfn' else r.choice('rww')
            acc = ('acc', form, name, rw)
            tags.add(form)
            if r.random() < 0.6:
                into_tasks(acc)
            else:
                by_first_thread(acc)
    for k, name in enumerate(stored):
        # the object the lock holds is one the first thread names too; two
        # locks may hold the same one, and then order nothing between them
        if k and r.random() < 0.5:
            cell = 'gs1'
            at = next(i for i, x in enumerate(body) if x[0] == 'gstore') + 1
            body.insert(at, ('gstore', name, cell))
        else:
            cell = f'gs{k + 1}'
            body[0:0] = [('decl', 'new', cell, None), ('gstore', name, cell)]
        use = ('acc', 'direct', cell, r.choice('rww'))
        if r.random() < 0.7:
            by_first_thread(use)
        else:
            into_tasks(use)
        tags.add('gstore')
    prog.body = body
    prog.globals = groups
    return tags


BLOCK_FORMS = ['g:drop', 'g:drop', 'g:copy', 'g:init', 'g:dropfn', 'g:late', 'g:late']


def block_forms(prog, seed):
    """The fifth writing (`--blocks`, #1755, #1756): uses of the cell
    globals by name, by a method or through a function become uses by a
    `drop` block, a `copy` block, an `init`, a function that ends a value,
    or a function named as a value before it is declared. At least one use
    is rewritten. Drawn from a stream of its own. Returns the tags."""
    r = random.Random(seed * 7368787 + 1755)
    kinds = prog.global_kinds()
    tags = {'blocks'}
    done = [0]

    def go(stmts, chance):
        res = []
        for s in stmts:
            if (s[0] == 'acc' and s[1] in ('g:direct', 'g:method', 'g:fn', 'g:fn2') and
                    kinds.get(s[2]) == 'cell' and r.random() < chance):
                form = r.choice(BLOCK_FORMS)
                tags.add(form)
                done[0] += 1
                s = ('acc', form, s[2], s[3])
            elif s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2], chance)) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1], chance)) + tuple(s[2:])
            res.append(s)
        return res

    body = go(prog.body, 0.6)
    if not done[0]:
        body = go(body, 1.0)
    prog.body = body
    return tags


VALUE_FORMS = ['g:' + how for how in tm.VALUE_FORMS]


def value_forms(prog, seed):
    """The sixth writing (`--values`, #1763): uses of the cell globals by
    name, by a method or through a function become uses through a function
    value the code that runs it can see: a `val` bound to the function or
    to a lambda that calls it, declared where it is used or at the start of
    `main`, called by its name or given to a function that calls what it is
    given, and the function given by name. At least one use is rewritten.
    Drawn from a stream of its own. Returns the tags."""
    r = random.Random(seed * 15485863 + 1763)
    kinds = prog.global_kinds()
    tags = {'values'}
    done = [0]

    def go(stmts, chance):
        res = []
        for s in stmts:
            if (s[0] == 'acc' and s[1] in ('g:direct', 'g:method', 'g:fn', 'g:fn2') and
                    kinds.get(s[2]) == 'cell' and r.random() < chance):
                form = r.choice(VALUE_FORMS)
                tags.add(form)
                done[0] += 1
                s = ('acc', form, s[2], s[3])
            elif s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2], chance)) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1], chance)) + tuple(s[2:])
            res.append(s)
        return res

    body = go(prog.body, 0.6)
    if not done[0]:
        body = go(body, 1.0)
    prog.body = body
    return tags


UNFOLLOWED_FORMS = ['g:' + how for how in tm.UNFOLLOWED_FORMS]


def unfollowed_forms(prog, seed):
    """The eighth writing (`--unfollowed`, #1763): uses of the cell globals
    by name, by a method or through a function become uses through a
    function value the code that runs it cannot follow, and writes of a
    lock global by a function become calls of that function through a
    field declared `threadsafe func` or plain `func`: for a lock that was
    given an object another binding names, the rule for such a lock
    (#1318) reads the call through the value as it reads the call by
    name. At least one use is rewritten. Drawn from a stream of its own. Returns the tags."""
    r = random.Random(seed * 49979687 + 17630)
    kinds = prog.global_kinds()
    tags = {'unfollowed'}
    done = [0]

    def go(stmts, chance):
        res = []
        for s in stmts:
            if (s[0] == 'acc' and s[1] in ('g:direct', 'g:method', 'g:fn', 'g:fn2') and
                    kinds.get(s[2]) == 'cell' and r.random() < chance):
                form = r.choice(UNFOLLOWED_FORMS)
                tags.add(form)
                done[0] += 1
                s = ('acc', form, s[2], s[3])
            elif (s[0] == 'acc' and s[1] == 'g:lockfn' and kinds.get(s[2]) == 'lock' and
                  r.random() < chance):
                form = r.choice(['g:tsfield', 'g:tsfield', 'g:pfield'])
                tags.add(form)
                s = ('acc', form, s[2], s[3])
            elif s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2], chance)) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1], chance))
            res.append(s)
        return res

    body = go(prog.body, 0.6)
    if not done[0]:
        body = go(body, 1.0)
    prog.body = body
    return tags


PROMISED_FORMS = ['g:' + how for how in tm.PROMISED_FORMS]


def promised_forms(prog, seed):
    """The writing `--promised` (#2175): uses of the cell globals by name,
    by a method or through a function become uses through a `threadsafe
    func` made from the function that does it: a named function, a lambda
    that calls it or a `val` bound to it, stored in a list, a field, a
    global or a declared `val`, or given to a function that calls it. The
    thread that made the use makes the call, so the run and the races are
    what they were; the documented verdict rejects the program where the
    value is made when the function writes a cell global or reads one that
    is written, in a task or not. At least one use is rewritten. Drawn
    from a stream of its own. Returns the tags."""
    r = random.Random(seed * 86028121 + 2175)
    kinds = prog.global_kinds()
    tags = {'promised'}
    done = [0]

    def go(stmts, chance):
        res = []
        for s in stmts:
            if (s[0] == 'acc' and s[1] in ('g:direct', 'g:method', 'g:fn', 'g:fn2') and
                    kinds.get(s[2]) == 'cell' and r.random() < chance):
                form = r.choice(PROMISED_FORMS)
                tags.add(form)
                done[0] += 1
                s = ('acc', form, s[2], s[3])
            elif s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2], chance)) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1], chance))
            res.append(s)
        return res

    body = go(prog.body, 0.4)
    if not done[0]:
        body = go(body, 1.0)
    prog.body = body
    return tags


OBJECT_FORMS = ['vo:method', 'vo:method', 'vo:field', 'vo:static', 'vo:part', 'vo:arg']


def object_forms(prog, seed):
    """The seventh writing (`--objects`, #1829): every `var` the program
    declares holds an object instead of an `Int`, or an interface value
    whose object it is, and each use of it is made the way an object is
    used: a method (`readonly` to read), a method of a part of it, the
    method named through its type, a function given it (as a `var`
    argument to write), or a field. A program with no `var` gets one,
    declared first, with two or three uses by tasks and by the first
    thread. A use is the access of the cell it was, so for a program that
    had a `var` the run, the races and the documented verdict are those of
    the program of the same seed without the flag. Drawn from a stream of
    its own. Returns the tags."""
    r = random.Random(seed * 32452843 + 1829)
    body = list(prog.body)
    tags = {'objects'}

    def inject(stmts, what, chance, done):
        res = []
        for s in stmts:
            if s[0] == 'spawn' and r.random() < chance:
                inner = list(s[2])
                inner.insert(r.randrange(len(inner) + 1), what)
                s = ('spawn', s[1], inner)
                done[0] += 1
            elif s[0] == 'spawn':
                s = ('spawn', s[1], inject(s[2], what, chance, done))
            elif s[0] in ('loop', 'if0'):
                s = (s[0], inject(s[1], what, chance, done)) + tuple(s[2:])
            res.append(s)
        return res

    if not any(s[0] == 'decl' and s[1] == 'var' for s in tm._walk(body)):
        tags.add('vo:added')
        name = 'tally1'
        for _ in range(r.choice([2, 2, 3])):
            acc = ('acc', 'var', name, r.choice('rww'))
            if r.random() < 0.6:
                done = [0]
                body = inject(body, acc, 0.5, done)
                if not done[0]:
                    body = inject(body, acc, 1.0, done)
                if not done[0]:
                    at = r.randrange(len(body) + 1)
                    body[at:at] = [('spawn', 'ot', [acc])] + \
                        ([('await', 'ot')] if r.random() < 0.5 else [])
            else:
                first = max([i for i, s in enumerate(body) if s[0] == 'decl'] + [-1]) + 1
                body.insert(r.randint(first, len(body)), acc)
        body.insert(0, ('decl', 'var', name, None))

    kinds = {}

    def go(stmts):
        res = []
        for s in stmts:
            if s[0] == 'decl' and s[1] == 'var':
                kinds[s[2]] = 'viface' if r.random() < 0.25 else 'vobj'
                tags.add(kinds[s[2]])
                s = ('decl', kinds[s[2]], s[2], s[3])
            elif s[0] == 'acc' and s[1] in ('var', 'vlam'):
                form = 'vo:iface' if kinds[s[2]] == 'viface' else r.choice(OBJECT_FORMS)
                tags.add(form)
                s = ('acc', form, s[2], s[3])
            elif s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2])) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1])) + tuple(s[2:])
            res.append(s)
        return res

    prog.body = go(body)
    return tags


def place_forms(prog, seed):
    """The eighth writing (`--places`, #2168): most of the accesses of a
    cell by its handle, a field or a list element, plain or by a method,
    are written as one of tm.PLACES. Every one writes or reads the cell the plain access
    does, so the run, the races and the documented verdict are those of
    the program of the same seed without the flag, but for a task that
    signals: only `h.f` before the signal keeps the shape of 6.9.8. Drawn
    from a stream of its own. Returns the tags."""
    r = random.Random(seed * 49979687 + 2168)
    tags = {'places'}
    hows = sorted(tm.PLACES)

    def go(stmts):
        res = []
        for s in stmts:
            if s[0] == 'acc' and s[1] in tm.PLACE_HANDLES and len(s) == 4 and r.random() < 0.7:
                how = r.choice(hows)
                tags.add('p:' + how)
                s = s + (how,)
            elif s[0] in ('spawn', 'spawnr'):
                s = (s[0], s[1], go(s[2])) + tuple(s[3:])
            elif s[0] in ('loop', 'if0', 'pfor'):
                s = (s[0], go(s[1])) + tuple(s[2:])
            res.append(s)
        return res

    prog.body = go(prog.body)
    return tags


DECL_VIEW = {'new': 'cell', 'alias': 'alias', 'holder': 'holder', 'vholder': 'vholder',
             'list': 'list', 'tuple': 'tuple', 'weak': 'weak', 'mutexof': 'mutexof',
             'mutexh': 'mutexh', 'mutex': 'mutex', 'rwlock': 'rwlock', 'var': 'var',
             'pair': 'list'}


def parallel_turns(prog, seed):
    """The ninth writing (`--parallel`, #1830): a parallel `for` is added
    to the program, in the outer block or in a loop of it, whose body uses
    what is declared before it the ways a task does (every form of VIEWS),
    and may declare a new object, a second binding of an outer one, a
    holder or a lock of its own, and start a task. The two turns are two
    threads: a write of an object both reach is a race, whatever the write
    goes through. Drawn from a stream of its own; the trees without it are
    the ones of the same seed. Returns the tags of what was added."""
    r = random.Random(seed * 49979687 + 1830)
    body = list(prog.body)
    tags = {'parallel'}
    n = [0]

    def name(stem):
        n[0] += 1
        return f'p{stem}{n[0]}'

    def views_at(stmts):
        out = []
        for s in stmts:
            if s[0] == 'decl' and s[1] in DECL_VIEW:
                out.append((DECL_VIEW[s[1]], s[2]))
        return out

    def access(views, rw=None):
        kind, nm = r.choice(views)
        form = r.choice(VIEWS[kind])
        if form in tm.WRITE_ONLY:
            rw = 'w'
        if form == 'look':
            rw = 'r'
        rw = rw or r.choice('rrw')
        tags.add('p_' + form)
        return ('acc', form, nm, rw)

    def turn(views, each=None):
        cells = [nm for k, nm in views if k == 'cell']
        lists = [nm for k, nm in views if k == 'list']
        inner = []
        local = list(views)
        how = r.choice(['outer', 'outer', 'outer', 'readers', 'new', 'alias', 'holder',
                        'newholder', 'lock', 'task', 'mixed', 'element', 'each', 'each',
                        'owntask', 'inner', 'closure'])
        variables = [nm for k, nm in views if k == 'var']
        if how == 'closure' and not variables:
            how = 'outer'
        if how in ('alias', 'holder', 'lock') and not cells:
            how = 'outer'
        if how == 'element' and not lists:
            how = 'outer'
        if how == 'each' and each is None:
            how = 'outer'
        tags.add('pturn_' + how)
        if how == 'each':
            # the loop variable: this turn's element, which may be the
            # handle the other turn's element is
            return [access([('alias', each)]) for _ in range(r.randint(1, 2))]
        if how == 'closure':
            # a `var` of the outer block, used by a closure of the turn
            return [('acc', 'vlam', r.choice(variables), r.choice('rww'))]
        if how == 'owntask':
            # an object of the turn's own, shared with a task of the turn
            a = name('fresh')
            h = name('child')
            inner += [('decl', 'new', a, None), ('spawn', h, [access([('cell', a)])])]
            if r.random() < 0.8:
                inner.append(('await', h))
            inner.append(access([('cell', a)]))
            return inner
        if how == 'inner':
            # a parallel `for` of the turn, over the turn's own object or
            # over what the outer block declared
            a = name('fresh')
            inner.append(('decl', 'new', a, None))
            local = [('cell', a)] if r.random() < 0.6 else list(views) + [('cell', a)]
            inner.append(('pfor', [access(local) for _ in range(r.randint(1, 2))]))
            if r.random() < 0.5:
                inner.append(access([('cell', a)]))
            return inner
        if how == 'element':
            a = name('item')
            inner.append(('decl', 'element_alias', a, r.choice(lists)))
            local = [('alias', a)]
        if how == 'readers':
            return [access(views, 'r') for _ in range(r.randint(1, 3))]
        if how == 'new':
            a = name('fresh')
            inner.append(('decl', 'new', a, None))
            local = [('cell', a)]
        elif how == 'alias':
            a = name('again')
            inner.append(('decl', 'alias', a, r.choice(cells)))
            local = [('alias', a)]
        elif how in ('holder', 'newholder'):
            cell = r.choice(cells) if how == 'holder' else name('fresh')
            if how == 'newholder':
                inner.append(('decl', 'new', cell, None))
            a = name('holder')
            inner.append(('decl', 'holder', a, cell))
            local = [('holder', a)]
        elif how == 'lock':
            # a lock of the turn's own orders nothing between two turns
            a = name('lock')
            inner.append(('decl', 'mutexof', a, r.choice(cells)))
            local = [('mutexof', a)]
        elif how == 'task':
            h = name('child') if r.random() < 0.7 else None
            # (a task only borrows a plain list, E0328)
            views = [v for v in views if not v[1].startswith('ppair')] or views
            inner.append(('spawn', h, [access(views)]))
            if h and r.random() < 0.8:
                inner.append(('await', h))
            if r.random() < 0.5:
                inner.append(access(views))
            return inner
        elif how == 'mixed':
            a = name('fresh')
            inner.append(('decl', 'new', a, None))
            local = list(views) + [('cell', a)] * 2
        for _ in range(r.randint(1, 2)):
            inner.append(access(local))
        return inner

    # the outer block after its last declaration, or a loop of it
    first = max([i for i, s in enumerate(body) if s[0] == 'decl'] + [-1]) + 1
    views = views_at(body[:first])
    over = None
    cells = [nm for k, nm in views if k == 'cell']
    if cells and r.random() < 0.3:
        # the loop runs over a list that holds one handle twice
        tags.add('pfor_over_list')
        over = (name('pair'), name('each'))
        body.insert(first, ('decl', 'pair', over[0], r.choice(cells)))
        first += 1
        views.append(('list', over[0]))

    # (a stream of its own: the turns are the ones they were)
    rs = random.Random(seed * 86028121 + 1830)

    def one_at_a_time(views, inner):
        # Every turn takes one lock of the outer block first and holds it to
        # its end: the turns run one at a time, whatever they write.
        named = {x[2] for x in tm._walk(inner) if x[0] == 'acc'}
        locks = [nm for k, nm in views if k in ('mutex', 'mutexof', 'mutexh') and nm not in named]
        if not locks or rs.random() >= 0.2 or \
                any(x[0] in ('spawn', 'spawnr', 'pfor') or
                    (x[0] == 'acc' and x[1] in ('detach', 'vlam')) for x in tm._walk(inner)):
            return inner
        tags.add('pfor_one_at_a_time')
        return [('turnlock', rs.choice(locks), name('turnguard'))] + inner

    def loop_of(views):
        if over:
            return ('pfor', one_at_a_time(views, turn(views, over[1])), over[0], over[1])
        return ('pfor', one_at_a_time(views, turn(views)))
    if r.random() < 0.5:
        # nothing but the loop: its turns against each other
        tags.add('parallel_alone')
        body = body[:first]
    loops = [i for i, s in enumerate(body) if s[0] == 'loop' and i >= first]
    if loops and r.random() < 0.25:
        tags.add('pfor_in_loop')
        i = r.choice(loops)
        inner = list(body[i][1])
        # (not after a `continue`, and with the loop's own declarations)
        stop = next((k for k, s in enumerate(inner) if s[0] in ('if0', 'continue')), len(inner))
        at = r.randint(0, stop)
        inner.insert(at, loop_of(views + views_at(inner[:at])))
        body[i] = ('loop', inner)
    else:
        body.insert(r.randint(first, len(body)), loop_of(views))
    prog.body = body
    return tags


def element_turns(prog, seed):
    """The writing `--elements` (#2215): lists whose own element the turns
    of a parallel `for` over a range write. The lists are declared before
    everything else: plain lists, and lists in a `shared` object that may
    have a second binding. Each parallel `for` over a range (those of
    `--parallel`, the ones inside a turn included, and one more that is
    added) gets some of: the write of the turn's own element, a read of
    it, `len()`, and the ways to another element (a literal index, a
    computed one, the list given to a function, a loop over it), of the
    same list, of another list, or through another binding of the object.
    Drawn from a stream of its own; the trees without it are the ones of
    the same seed. Returns the tags of what was added."""
    r = random.Random(seed * 15485863 + 2215)
    tags = {'elements'}
    lists = ['slots1', 'slots2']
    decls = [('slots', n, 'list') for n in lists]
    boards = []
    if r.random() < 0.5:
        tags.add('elem_board')
        decls.append(('slots', 'board1', 'board'))
        boards.append('board1')
        if r.random() < 0.6:
            decls.append(('slots', 'again1', 'again', 'board1'))
            boards.append('again1')
        if r.random() < 0.5:
            decls.append(('slots', 'board2', 'board'))
            boards.append('board2')
            if r.random() < 0.3:
                decls.append(('slots', 'again2', 'again', 'board2'))
                boards.append('again2')
    safe = ['ownr', 'len']
    other = list(tm.ELEM_OTHER)

    def elems():
        how = r.choice(['own', 'own', 'own_other', 'own_other', 'own_other', 'readers',
                        'two_lists', 'two_lists', 'handles', 'handles', 'handles'])
        if how == 'handles' and len(boards) < 2:
            how = 'own_other'
        names = boards if how == 'handles' or (boards and r.random() < 0.3) else lists
        if how == 'two_lists' and len(names) < 2:
            names = lists
        a = r.choice(names)
        tags.add('pelem_' + how)
        out = []
        if how != 'readers':
            out.append(('elem', a, 'own'))
        if how == 'own':
            out += [('elem', a, r.choice(safe)) for _ in range(r.randint(0, 2))]
        elif how in ('own_other', 'readers'):
            out += [('elem', a, r.choice(other + safe)) for _ in range(r.randint(1, 2))]
        else:
            b = r.choice([n for n in names if n != a])
            out += [('elem', b, r.choice(other + safe + ['own']))
                    for _ in range(r.randint(1, 2))]
        r.shuffle(out)
        return out

    def into(body, nested, serial):
        # (after the lock of turns that run one at a time)
        new = list(body)
        for e in elems():
            new.insert(r.randint(1 if serial else 0, len(new)), e)
        if nested:
            tags.add('pelem_nested')
        return new

    def go(stmts, nested):
        out = []
        for s in stmts:
            if s[0] == 'pfor':
                serial = bool(s[1]) and s[1][0][0] == 'turnlock'
                inner = go(s[1], True)
                if len(s) == 2 and r.random() < 0.7:
                    inner = into(inner, nested, serial)
                out.append(('pfor', inner) + tuple(s[2:]))
            elif s[0] in ('loop', 'if0'):
                out.append((s[0], go(s[1], nested)) + tuple(s[2:]))
            else:
                # (a task is not entered: it only borrows a plain list, E0328)
                out.append(s)
        return out

    body = go(prog.body, False)
    first = max([i for i, s in enumerate(body) if s[0] == 'decl'] + [-1]) + 1
    if r.random() < 0.6 or not any(s[0] == 'elem' for s in tm._walk(body)):
        tags.add('pelem_loop')
        inner = into([], False, False)
        if r.random() < 0.2:
            # a parallel `for` of the turn
            inner.insert(r.randint(0, len(inner)), ('pfor', into([], True, False)))
        body.insert(r.randint(first, len(body)), ('pfor', inner))
    prog.body = decls + body
    return tags


def view_turns(prog, seed):
    """The writing `--views` (#2323), over the lists of `--elements`: some
    of what a turn does with a list is done through a view instead. A
    writable view (`view_mut()`), used to write element 0, the turn's own
    element or only to read, bound to a `val` or given to a function; room
    made with `spare()` and added with `commit()`; and a read-only view of
    the turn's own element. Every form but the last is a write of the list
    and rejected; the last is a use of the whole list. Drawn from a stream
    of its own, after `--elements` has drawn from its, so the trees without
    it are the ones of the same seed. Returns the tags of what was added."""
    r = random.Random(seed * 32452843 + 2323)
    tags = {'views'}
    forms = list(tm.ELEM_VIEW_WRITES) + list(tm.ELEM_VIEW_READS) * 2
    done = [0]

    def go(stmts, force):
        out = []
        for s in stmts:
            if s[0] == 'elem' and (force or r.random() < 0.3):
                form = r.choice(forms)
                tags.add('pview_' + form)
                done[0] += 1
                # (the own write stays in half of them: a view beside it)
                if s[2] == 'own' and r.random() < 0.5:
                    out.append(s)
                out.append(('elem', s[1], form))
                force = False
            elif s[0] in ('pfor', 'loop', 'if0'):
                out.append((s[0], go(s[1], force)) + tuple(s[2:]))
                force = False
            else:
                out.append(s)
        return out

    body = go(prog.body, False)
    if not done[0]:
        body = go(prog.body, True)
    prog.body = body
    return tags


TURN_FORMS = {
    'tvar': {'w': ['fn', 'fn', 'fn2', 'val', 'arg', 'drop'],
             'r': ['fn', 'fn2', 'val', 'arg', 'drop', 'name', 'name']},
    'tcell': {'w': ['cfn'], 'r': ['cfn']},
    'tbook': {'w': ['bput'], 'r': ['bsize']},
}


def RENAMED():
    return os.environ.get('THREAD_FUZZ_RENAMED') == '1'


def turn_globals(prog, seed):
    """The writing `--turns` (#2325): globals that the turns of the
    parallel `for` loops use through functions. Each loop may get one of:
    a write by a function; reads only; writes under the lock; a write
    under the lock and one without; the turn's own element of the list,
    alone, beside a function that reads the list, or made by a function;
    a function that writes another element; a write by name. One more
    loop is added that holds nothing else. Drawn from a stream of its own.
    Returns the tags of what was added."""
    r = random.Random(seed * 32452843 + 2325)
    tags = {'turns'}
    globs = [('tv1', 'tvar')]
    if r.random() < 0.4:
        globs.append(('tv2', 'tvar'))
    if r.random() < 0.5 or RENAMED():
        globs.append(('tc1', 'tcell'))
    if r.random() < 0.7:
        globs.append(('tx1', 'tlist'))
    if r.random() < 0.4:
        globs.append(('tb1', 'tbook'))
    lock = {}
    if r.random() < 0.5:
        globs.append(('tm1', 'tlock'))
        lock = {'tm1': 'tv1'}
    plain = [(n, k) for n, k in globs if k in ('tvar', 'tcell', 'tbook')]
    if RENAMED():
        # most of what the turns use is the cell
        plain += [('tc1', 'tcell')] * 3
        route = random.Random(seed * 49979687 + 3788).choice(sorted(tm.TURN_ROUTES))
        prog.turn_routes = {'tc1': route}
        tags.add('troute_' + route)
    lists = [n for n, k in globs if k == 'tlist']
    n = [0]

    def use(rw, names=None):
        name, kind = r.choice(names or plain)
        return ('tg', r.choice(TURN_FORMS[kind][rw]), name, rw)

    def turn(ranged):
        hows = ['writer', 'writer', 'readers', 'readers', 'mixed', 'by_name']
        if lock:
            hows += ['locked', 'locked', 'locked_and_not', 'lock_here']
        if lists:
            hows += ['put', 'first']
            if ranged:
                hows += ['own', 'own_first', 'own_first', 'own_len', 'own_fn', 'own_reader']
        how = r.choice(hows)
        tags.add('tturn_' + how)
        guarded = [('tv1', 'tvar')]
        if how == 'writer':
            out = [use('w')] + [use(r.choice('rw')) for _ in range(r.randint(0, 1))]
        elif how == 'readers':
            out = [use('r') for _ in range(r.randint(1, 3))]
        elif how == 'mixed':
            out = [use('r'), use('w')]
        elif how == 'by_name':
            out = [('tg', 'name', r.choice([x for x, k in plain if k == 'tvar']), 'w')]
        elif how == 'locked':
            out = [('tg', 'locked', 'tv1', 'w') for _ in range(r.randint(1, 2))]
            if r.random() < 0.4:
                out.append(('tg', 'lockhere', 'tv1', r.choice('rw')))
        elif how == 'locked_and_not':
            out = [('tg', 'locked', 'tv1', 'w'), use(r.choice('rww'), guarded)]
        elif how == 'lock_here':
            out = [('tg', 'lockhere', 'tv1', r.choice('rww')) for _ in range(r.randint(1, 2))]
        elif how == 'put':
            out = [('tg', r.choice(['put', 'sort']), lists[0], 'w')]
        elif how == 'first':
            out = [('tg', r.choice(['first', 'len']), lists[0], 'r')]
        elif how == 'own':
            out = [('tg', 'own', lists[0], 'w')] + \
                  [use('r', [x for x in plain if x[1] == 'tvar']) for _ in range(r.randint(0, 1))]
        elif how == 'own_first':
            out = [('tg', 'own', lists[0], 'w'), ('tg', 'first', lists[0], 'r')]
        elif how == 'own_len':
            out = [('tg', 'own', lists[0], 'w'), ('tg', 'len', lists[0], 'r')]
        elif how == 'own_fn':
            out = [('tg', 'ownfn', lists[0], 'w')]
        else:
            # the function reads another global than the list
            out = [('tg', 'own', lists[0], 'w'), use('r')]
        r.shuffle(out)
        return out, how

    def add(inner, ranged):
        uses, how = turn(ranged)
        new = list(inner)
        first = 1 if new and new[0][0] == 'turnlock' else 0
        for u in uses:
            # a task of the turn makes the use: it is in the turn
            if u[1] not in ('own', 'ownfn', 'name') and r.random() < 0.15:
                n[0] += 1
                h = f'tchild{n[0]}'
                tags.add('tturn_task')
                at = r.randint(first, len(new))
                new[at:at] = [('spawn', h, [u]), ('await', h)]
            else:
                new.insert(r.randint(first, len(new)), u)
        return new

    def go(stmts, in_loop):
        out = []
        for s in stmts:
            if s[0] == 'pfor':
                inner = go(s[1], True)
                if r.random() < 0.6:
                    inner = add(inner, len(s) == 2 and not in_loop)
                out.append(('pfor', inner) + tuple(s[2:]))
            elif s[0] in ('spawn', 'spawnr'):
                inner = go(s[2], in_loop)
                if not in_loop and r.random() < 0.15:
                    tags.add('tturn_other_task')
                    inner.insert(r.randint(0, len(inner)), use(r.choice('rw')))
                out.append((s[0], s[1], inner) + tuple(s[3:]))
            elif s[0] in ('loop', 'if0'):
                out.append((s[0], go(s[1], in_loop)) + tuple(s[2:]))
            else:
                out.append(s)
        return out

    body = go(prog.body, False)
    first = max([i for i, s in enumerate(body) if s[0] in ('decl', 'slots', 'gstore')] + [-1]) + 1
    if r.random() < 0.7 or not any(s[0] == 'tg' for s in tm._walk(body)):
        tags.add('tturn_alone')
        body.insert(r.randint(first, len(body)), ('pfor', add([], True)))
    if r.random() < 0.5:
        tags.add('tturn_first_thread')
        body.insert(r.randint(first, len(body)), use(r.choice('rw')))
    prog.body = body
    prog.turn_globals = globs
    prog.turn_lock = lock
    return tags


def owned_turns(prog, seed):
    """The writing `--owned` (#3284): a list global of which the turns of
    a parallel `for` write their own elements, in `main` or in a function,
    beside other uses of the list: by the turns themselves, by a task that
    may run at the same time, by the first thread, by name, through a
    function, and as a parameter the list is lent for. In most trees
    nothing else is left, so that the one use decides. Drawn from a stream
    of its own. Returns the tags of what was added."""
    r = random.Random(seed * 86028121 + 3284)
    tags = {'owned'}
    name = 'ox1'
    reads, writes = ['first', 'len', 'sum', 'at'], ['put', 'sort', 'ownfn']

    def loop():
        if r.random() < 0.35:
            tags.add('owned_in_function')
            return ('tg', 'fill', name, 'w')
        inner = [('tg', 'own', name, 'w') for _ in range(r.choice([1, 1, 2]))]
        if r.random() < 0.3:
            how = r.choice(reads + writes)
            tags.add('owned_turn_' + how)
            inner.insert(r.randint(0, len(inner)), ('tg', how, name, 'r' if how in reads else 'w'))
        if r.random() < 0.1:
            tags.add('owned_nested')
            return ('pfor', [('pfor', inner)])
        return ('pfor', inner)

    def use():
        how = r.choice(reads + reads + ['put', 'sort'])
        return ('tg', how, name, 'r' if how in reads else 'w')

    new = []
    for i in range(r.randint(1, 3)):
        what = r.choice(['alone', 'alone', 'first', 'task', 'task', 'two', 'beside', 'in_task'])
        tags.add('owned_' + what)
        if what == 'alone':
            new.append(loop())
        elif what == 'first':
            new += r.sample([loop(), use()], 2)
        elif what == 'task':
            # awaited before the loop, or while it runs
            seq = [('spawn', f'otask{i}', [use()]), loop(), ('await', f'otask{i}')]
            if r.random() < 0.4:
                seq = [seq[0], seq[2], seq[1]]
            new += seq
        elif what == 'two':
            new += [('spawn', f'otask{i}', [('tg', 'fill', name, 'w')]), loop(),
                    ('await', f'otask{i}')]
        elif what == 'beside':
            new.append(('tg', 'beside', name, 'w'))
        else:
            new += [('spawn', f'otask{i}', [loop()]), ('await', f'otask{i}')]
    if r.random() < 0.7:
        prog.body = new
    else:
        body = list(prog.body)
        first = max([i for i, s in enumerate(body) if s[0] in ('decl', 'slots', 'gstore')] +
                    [-1]) + 1
        body[r.randint(first, len(body)):0] = new
        prog.body = body
    prog.turn_globals = list(prog.turn_globals) + [(name, 'tlist')]
    return tags


def pointer_turns(prog, seed):
    """The writing `--pointers` (#2329): lists of their own that a turn
    reaches under a second name made before the loop. A
    list in an object, with a checked pointer to the object in a local or
    in a field of another object; and a list of lists with a plain `for`
    over it around the parallel `for`, whose variable is a row in place.
    Each gets a parallel `for` over a range of its own: the write of the
    turn's own element or not, and one or two uses through the second
    name, of every form of `--elements` that reads. Drawn from a stream of
    its own, so
    the trees without it are the ones of the same seed. Returns the tags of
    what was added."""
    r = random.Random(seed * 49979687 + 2329)
    tags = {'pointers'}
    reads = ['ownr', 'len'] + list(tm.ELEM_OTHER)
    decls, loops = [], []
    which = r.choice(['ptr', 'ptr', 'row', 'row', 'both'])
    if which in ('ptr', 'both'):
        how = r.choice(['ptr', 'ptr', 'hold'])
        tags.add('pptr_' + how)
        decls += [('slots', 'shelf1', 'shelf'), ('slots', 'far1', how, 'shelf1')]
        inner = [('elem', 'far1', r.choice(reads)) for _ in range(r.randint(1, 2))]
        if r.random() < 0.7:
            tags.add('pptr_own')
            inner.append(('elem', 'shelf1', 'own'))
        if r.random() < 0.3:
            inner.append(('elem', 'shelf1', r.choice(reads)))
        r.shuffle(inner)
        loops.append(('pfor', inner))
    if which in ('row', 'both'):
        tags.add('prow')
        decls.append(('slots', 'grid1', 'grid'))
        inner = [('elem', 'row1', r.choice(reads)) for _ in range(r.randint(1, 2))]
        if r.random() < 0.75:
            tags.add('prow_own')
            inner.append(('elem', r.choice(['grid1.0', 'grid1.1']), 'own'))
        if r.random() < 0.3:
            inner.append(('elem', r.choice(['grid1.0', 'grid1.1']), r.choice(reads)))
        r.shuffle(inner)
        loops.append(('each', [('pfor', inner)], 'grid1', 'row1'))
    body = list(prog.body)
    first = max([i for i, s in enumerate(body) if s[0] in ('decl', 'slots')] + [-1]) + 1
    for loop in loops:
        body.insert(r.randint(first, len(body)), loop)
    prog.body = body[:first] + decls + body[first:]
    return tags


def generate(seed, handles=False, closures=False, globals_=False, blocks=False, values=False,
             deep=False, objects=False, unfollowed=False, places=False, parallel=False):
    blocks = blocks or deep
    g = Gen(seed)
    p = g.program()
    if results_channel(p, seed):
        g.tags.add('results_channel')
    if parallel:
        g.tags |= parallel_turns(p, seed)
    # `--elements` (#2215): a setting of the whole run, as `--takes` is.
    if os.environ.get('THREAD_FUZZ_ELEMENTS') == '1' or os.environ.get('THREAD_FUZZ_VIEWS') == '1':
        g.tags |= element_turns(p, seed)
    # `--views` (#2323): the same, over the lists of `--elements`.
    if os.environ.get('THREAD_FUZZ_VIEWS') == '1':
        g.tags |= view_turns(p, seed)
    # `--pointers` (#2329): lists under a second name, beside those.
    if os.environ.get('THREAD_FUZZ_POINTERS') == '1':
        g.tags |= pointer_turns(p, seed)
    if places:
        g.tags |= place_forms(p, seed)
    if objects:
        g.tags |= object_forms(p, seed)
    if closures:
        g.tags |= hidden_values(p, seed)
    # `--promised` (#2175): a setting of the whole run, as `--takes` is.
    promised = os.environ.get('THREAD_FUZZ_PROMISED') == '1'
    if globals_ or blocks or values or unfollowed or promised:
        g.tags |= global_values(p, seed)
    if blocks:
        g.tags |= block_forms(p, seed)
    if values:
        g.tags |= value_forms(p, seed)
    if unfollowed:
        g.tags |= unfollowed_forms(p, seed)
    if promised:
        g.tags |= promised_forms(p, seed)
    # `--turns` (#2325): a setting of the whole run, as `--takes` is. Last:
    # no other writing rewrites its statements.
    if os.environ.get('THREAD_FUZZ_TURNS') == '1':
        g.tags |= turn_globals(p, seed)
    # `--owned` (#3284): the same.
    if os.environ.get('THREAD_FUZZ_OWNED') == '1':
        g.tags |= owned_turns(p, seed)
    if deep:
        g.tags.add('deep')
    p.tags = sorted(g.tags)
    p.handles = handles
    p.deep = deep
    # `--takes` (#1473): the direct writes are takes of an optional field.
    # A setting of the whole run, read from the environment so that the
    # worker processes have it too.
    p.takes = os.environ.get('THREAD_FUZZ_TAKES') == '1'
    return p


# ------------------------------------------------------ the stored cases
#
# Programs the checker once accepted with a race. Each must be MISSED by a
# compiler from before its fix and rejected since.

def _case(*body):
    return tm.Prog(list(body))


def _gcase(groups, *body):
    """A case with globals: GROUPS as `Prog.globals`."""
    return tm.Prog(list(body), globals=groups)


C = 'cell'
CASES = {
    # #1263: a handle bound again on each turn is the same object.
    '1263_loop_alias_lost': _case(
        ('decl', 'new', C, None),
        ('loop', [('decl', 'alias', 'again', C),
                  ('spawn', 't', [('acc', 'direct', 'again', 'w')]),
                  ('if0', [('continue',)]),
                  ('await', 't')]),
        ('acc', 'direct', C, 'r')),
    '1263_loop_alias_overlap': _case(
        ('decl', 'new', C, None),
        ('loop', [('decl', 'alias', 'again', C),
                  ('spawn', None, [('acc', 'direct', 'again', 'w')])])),
    '1263_await_child': _case(
        ('decl', 'new', C, None),
        ('spawn', 'outer', [('spawn', None, [('acc', 'direct', C, 'w')])]),
        ('await', 'outer'),
        ('acc', 'direct', C, 'r')),
    # #1268: an object reached through a container.
    '1268_field': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('spawn', 't', [('acc', 'field', 'box', 'w')]),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    '1268_element': _case(
        ('decl', 'new', C, None), ('decl', 'list', 'items', C),
        ('spawn', 't', [('acc', 'elem', 'items', 'w')]),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    '1268_tuple': _case(
        ('decl', 'new', C, None), ('decl', 'tuple', 'pair', C),
        ('spawn', 't', [('acc', 'tuple', 'pair', 'w')]),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    '1268_weak': _case(
        ('decl', 'new', C, None), ('decl', 'weak', 'back', C),
        ('spawn', 't', [('acc', 'weak', 'back', 'w')]),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    '1268_task_sends': _case(
        ('decl', 'new', C, None), ('decl', 'hchan', 'pipe', None),
        ('spawn', 'r', [('acc', 'recvh', 'pipe', 'w')]),
        ('spawn', 'outer', [('sendh', 'pipe', C)]),
        ('await', 'outer'),
        ('acc', 'direct', C, 'r'), ('await', 'r')),
    # #1296: an access after the signal, a method on a field's handle, a
    # handle from a lock that has an unguarded twin.
    'stored_element_alias': _case(
        ('decl', 'new', C, None), ('decl', 'list', 'items', C),
        ('decl', 'element_alias', 'a', 'items'),
        ('spawn', 't', [('acc', 'direct', 'a', 'w')]), ('acc', 'direct', C, 'r'), ('await', 't')),
    'stored_field_alias': _case(
        ('decl', 'new', C, None), ('decl', 'parcel', 'box', C),
        ('decl', 'field_alias', 'a', 'box'),
        ('spawn', 't', [('acc', 'direct', 'a', 'w')]), ('acc', 'direct', C, 'r'), ('await', 't')),
    'stored_field_ordered': _case(
        ('decl', 'new', C, None), ('decl', 'parcel', 'box', C),
        ('decl', 'field_alias', 'a', 'box'),
        ('spawn', 't', [('acc', 'direct', 'a', 'w')]), ('await', 't'), ('acc', 'direct', C, 'r')),
    'stored_global': _case(
        ('decl', 'global', 'g', None), ('spawn', 't', [('acc', 'global_read', 'g', 'r')]),
        ('acc', 'global_store', 'g', 'w'), ('await', 't')),
    'stored_global_ordered': _case(
        ('decl', 'global', 'g', None), ('spawn', 't', [('acc', 'global_read', 'g', 'r')]),
        ('await', 't'), ('acc', 'global_store', 'g', 'w')),
    '1296_after_flag': _case(
        ('decl', 'flag', 'ready', None), ('decl', 'new', C, None),
        ('decl', 'vholder', 'box', C),
        ('spawn', 't', [('acc', 'direct', C, 'w'), ('set', 'ready'),
                        ('acc', 'hmethod', 'box', 'w')]),
        ('wait', 'ready', 'break'),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    '1296_after_send': _case(
        ('decl', 'chan', 'done', None), ('decl', 'new', C, None),
        ('decl', 'vholder', 'box', C),
        ('spawn', 't', [('acc', 'direct', C, 'w'), ('send', 'done'),
                        ('acc', 'hmethod', 'box', 'w')]),
        ('recv', 'done'),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    '1296_field_method': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('spawn', 't', [('acc', 'fmethod', 'box', 'w')]),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    # #1405: a lock declared in a loop is another lock on each turn, so the
    # tasks of two turns hold different locks around one object.
    '1405_lock_each_turn': _case(
        ('decl', 'new', C, None),
        ('loop', [('decl', 'mutexof', 'lock', C),
                  ('spawn', None, [('acc', 'guard', 'lock', 'w')])])),
    # #1408: tasks of a loop under one lock, each sending a new object the
    # first thread then writes. No race, and accepted.
    '1408_workers_send_new': _case(
        ('decl', 'mutex', 'lock', None), ('decl', 'hchan', 'results', None),
        ('loop', [('spawn', None, [('acc', 'guard', 'lock', 'w'), ('sendn', 'results')])]),
        ('loop', [('acc', 'recvh', 'results', 'w')])),
    # a send of a new object beside a task that holds a received handle,
    # or after a send of a handle, is no access (#1505)
    '1505_receiver_beside_new_send': _case(
        ('decl', 'hchan', 'results', None), ('decl', 'new', C, None),
        ('decl', 'hchan', 'pipe', None),
        ('spawn', 'r', [('acc', 'recvh', 'pipe', 'w'), ('sendn', 'results')]),
        ('spawn', 's', [('sendh', 'pipe', C), ('sendn', 'results')]),
        ('await', 's'), ('await', 'r'), ('acc', 'recvh', 'results', 'r')),
    '1505_new_send_after_handle': _case(
        ('decl', 'hchan', 'results', None), ('decl', 'new', C, None),
        ('decl', 'tuple', 'pair', C), ('decl', 'hchan', 'pipe', None), ('drain', 'pipe'),
        ('spawn', 's', [('sendh', 'pipe', C), ('sendn', 'results')]),
        ('await', 's'), ('acc', 'recvh', 'results', 'w')),
    # what the send reads to make the object is still an access
    '1505_new_send_reads_racing': _case(
        ('decl', 'hchan', 'results', None), ('decl', 'new', C, None),
        ('spawn', 't', [('sendn', 'results', ('acc', 'direct', C, 'r'))]),
        ('acc', 'direct', C, 'w'), ('await', 't'), ('acc', 'recvh', 'results', 'w')),
    '1296_guard_twin': _case(
        ('decl', 'new', C, None), ('decl', 'mutexof', 'lock', C),
        ('spawn', 't', [('acc', 'guard', 'lock', 'w')]),
        ('acc', 'direct', C, 'w'), ('await', 't')),
    '1296_var_holder': _case(
        ('decl', 'new', C, None), ('decl', 'vholder', 'box', C),
        ('spawn', 't', [('acc', 'hmethod', 'box', 'w')]),
        ('acc', 'direct', C, 'w'), ('await', 't')),
    # #1296: the handle is inside a value of an interface type.
    '1296_interface_handoff': _case(
        ('decl', 'new', C, None), ('decl', 'wchan', 'pipe', None),
        ('spawn', 'r', [('acc', 'recvw', 'pipe', 'w')]),
        ('spawn', 'outer', [('decl', 'work', 'job', C), ('sendh', 'pipe', 'job')]),
        ('await', 'outer'),
        ('acc', 'direct', C, 'r'), ('await', 'r')),
    # #1318: two readers do not conflict, also through a function.
    '1318_readers': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('decl', 'alias', 'twin', C),
        ('spawn', 't', [('acc', 'look', 'twin', 'r'), ('acc', 'fmethod', 'box', 'r')]),
        ('acc', 'look', C, 'r'), ('acc', 'method', C, 'r'), ('await', 't')),
    '1318_reader_and_writer': _case(
        ('decl', 'new', C, None),
        ('spawn', 't', [('acc', 'look', C, 'r')]),
        ('acc', 'touch', C, 'w'), ('await', 't')),
    # #1318, #1324: no race, and accepted. Each aggregate is built from new
    # objects and only used in place, so what one reaches the other does
    # not; an object the task alone uses is not the one it published.
    '1318_distinct_holders': _case(
        ('decl', 'new', 'one', None), ('decl', 'holder', 'a', 'one'),
        ('decl', 'new', 'two', None), ('decl', 'holder', 'b', 'two'),
        ('spawn', 't', [('acc', 'hmethod', 'a', 'w')]),
        ('acc', 'hmethod', 'b', 'w'), ('await', 't')),
    '1318_signal_then_other_object': _case(
        ('decl', 'chan', 'done', None), ('decl', 'new', C, None),
        ('decl', 'new', 'mine', None),
        ('spawn', 't', [('acc', 'direct', C, 'w'), ('send', 'done'),
                        ('acc', 'direct', 'mine', 'w')]),
        ('recv', 'done'),
        ('acc', 'direct', C, 'w'), ('await', 't')),
    # #1324: after the signal the task writes an object the starter uses
    # too: the signal orders nothing about it.
    '1324_signal_own_then_starter': _case(
        ('decl', 'chan', 'done', None), ('decl', 'new', C, None),
        ('decl', 'new', 'mine', None),
        ('spawn', 't', [('acc', 'direct', C, 'w'), ('send', 'done'),
                        ('acc', 'direct', 'mine', 'w')]),
        ('recv', 'done'),
        ('acc', 'direct', C, 'w'), ('acc', 'direct', 'mine', 'w'), ('await', 't')),
    # #1324: a lock guards what the object it holds reaches.
    '1324_lock_holds_holder': _case(
        ('decl', 'new', 'one', None), ('decl', 'mutexh', 'm', 'one'),
        ('spawn', 't', [('acc', 'gheld', 'm', 'w')]),
        ('acc', 'gheld', 'm', 'w'), ('await', 't')),
    # ... but not against a handle to the same cell used outside the lock.
    '1324_lock_twin': _case(
        ('decl', 'new', 'one', None), ('decl', 'mutexh', 'm', 'one'),
        ('spawn', 't', [('acc', 'gheld', 'm', 'w')]),
        ('acc', 'direct', 'one', 'w'), ('await', 't')),
    # #1324: the two aggregates are built from one cell.
    '1324_holders_of_one_cell': _case(
        ('decl', 'new', 'one', None), ('decl', 'holder', 'a', 'one'),
        ('decl', 'holder', 'b', 'one'),
        ('spawn', 't', [('acc', 'hmethod', 'a', 'w')]),
        ('acc', 'hmethod', 'b', 'w'), ('await', 't')),
    # #1318: a call through an interface value hides the object it reaches.
    '1318_interface_call': _case(
        ('decl', 'new', C, None), ('decl', 'wchan', 'pipe', None),
        ('decl', 'work', 'job', C), ('sendh', 'pipe', 'job'),
        ('spawn', 't', [('acc', 'recvw', 'pipe', 'w')]),
        ('acc', 'direct', C, 'w'), ('await', 't')),
    # #1211, found by this oracle on the compiler that had the fixes above.
    # Two tasks, each with its own binding of the object.
    '1211_sibling_alias': _case(
        ('decl', 'new', C, None), ('decl', 'alias', 'other', C),
        ('spawn', 'a', [('acc', 'direct', C, 'w')]),
        ('spawn', 'b', [('acc', 'direct', 'other', 'w')]),
        ('await', 'a'), ('await', 'b')),
    # A second task reads the object the first reaches through a list.
    '1211_sibling_element': _case(
        ('decl', 'new', C, None), ('decl', 'list', 'items', C),
        ('spawn', 'a', [('acc', 'elem', 'items', 'w')]),
        ('spawn', 'b', [('acc', 'method', C, 'r')]),
        ('await', 'a'), ('await', 'b')),
    # What a method or a callee may write is a write: the turns of a loop.
    '1211_loop_method': _case(
        ('decl', 'new', C, None),
        ('loop', [('decl', 'alias', 'again', C),
                  ('spawn', None, [('acc', 'method', 'again', 'w')])])),
    '1211_loop_call': _case(
        ('decl', 'new', C, None),
        ('loop', [('spawn', 't', [('acc', 'touch', C, 'w')])])),
    # The turns of a loop write an object none has an identity for.
    '1211_loop_field': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('loop', [('spawn', None, [('acc', 'fmethod', 'box', 'w')])])),
    # The task reads; the starter's method writes through a copy.
    '1211_starter_method': _case(
        ('decl', 'new', C, None), ('decl', 'alias', 'other', C),
        ('decl', 'vholder', 'box', C),
        ('spawn', 't', [('acc', 'method', 'other', 'r')]),
        ('acc', 'method', C, 'w'), ('await', 't')),
    # A function given the lock, and the handle kept outside the lock.
    '1211_lock_call_twin': _case(
        ('decl', 'new', C, None), ('decl', 'mutexof', 'lock', C),
        ('spawn', 't', [('acc', 'locked', 'lock', 'w')]),
        ('acc', 'direct', C, 'r'), ('await', 't')),
    # A handle sent to a task nothing joins, reached again through a field.
    '1211_sent_then_field': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('decl', 'hchan', 'pipe', None), ('drain', 'pipe'),
        ('sendh', 'pipe', C),
        ('acc', 'field', 'box', 'r')),
    '1211_task_sends_then_field': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('decl', 'hchan', 'pipe', None), ('drain', 'pipe'),
        ('spawn', 't', [('sendh', 'pipe', C)]), ('await', 't'),
        ('acc', 'field', 'box', 'r')),
    # #1299: a handle used after its guard is gone, in a callee.
    '1299_guard_released': _case(
        ('decl', 'mutex', 'lock', None),
        ('spawn', 't', [('acc', 'slip', 'lock', 'w')]),
        ('acc', 'slip', 'lock', 'w'), ('await', 't')),
    # #1343: two unnamed guards of one lock in one expression never return.
    '1343_lock_twice': _case(
        ('decl', 'mutex', 'lock', None),
        ('spawn', 't', [('acc', 'guard', 'lock', 'w')]),
        ('acc', 'relock', 'lock', 'r'), ('await', 't')),
    # #1467: a value that hides state (an object whose `func` field is a
    # closure writing a `var` it captured) crosses threads. By a task's
    # capture,
    '1467_capture': _case(
        ('decl', 'counter', 'kc', None),
        ('spawn', 'a', [('acc', 'k:obj', 'kc', 'w')]),
        ('acc', 'k:obj', 'kc', 'w'), ('await', 'a')),
    # as the result of a task that leaves another one running with it,
    '1467_result': _case(
        ('spawnr', 'a', [('decl', 'counter', 'kr', None),
                         ('spawn', None, [('acc', 'k:obj', 'kr', 'w')])], 'kr'),
        ('awaitr', 'a', 'kg'), ('acc', 'k:obj', 'kg', 'w')),
    # on a channel,
    '1467_channel': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'cchan:obj', 'kch', None),
        ('sendk', 'kch', 'kc', 'obj'),
        ('spawn', 'a', [('acc', 'krecv:obj', 'kch', 'w')]),
        ('acc', 'k:obj', 'kc', 'w'), ('await', 'a')),
    # and in a lock: the lock orders the tasks, and nothing orders them
    # with the copy outside it.
    '1467_mutex': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'cmutex:obj', 'km', 'kc'),
        ('spawn', 'a', [('acc', 'kguard:obj', 'km', 'w')]),
        ('acc', 'k:obj', 'kc', 'w'), ('await', 'a')),
    # The positions the fuzzer did not draw at first: a parallel `for`, a
    # global read through a function, an `RWLock` (two read guards order
    # nothing), and a `shared` object whose lock field holds it (#1419).
    '1467_parallel_for': _case(
        ('decl', 'counter', 'kc', None),
        ('pfor', [('acc', 'k:obj', 'kc', 'w')])),
    '1467_global': _case(
        ('spawn', 'a', [('acc', 'kglobal', None, 'w')]),
        ('acc', 'kglobal', None, 'w'), ('await', 'a')),
    '1467_rwlock': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'crwlock:obj', 'kl', 'kc'),
        ('spawn', 'a', [('acc', 'krguard:obj', 'kl', 'w')]),
        ('acc', 'krguard:obj', 'kl', 'w'), ('await', 'a')),
    '1419_lock_field': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'cvault:obj', 'kl', 'kc'),
        ('spawn', 'a', [('acc', 'kvault:obj', 'kl', 'w')]),
        ('acc', 'k:obj', 'kc', 'w'), ('await', 'a')),
    # Inside another value: a list, and an interface value.
    '1467_in_list': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'kw:list', 'kv', 'kc'),
        ('spawn', 'a', [('acc', 'k:list', 'kv', 'w')]),
        ('acc', 'k:obj', 'kc', 'w'), ('await', 'a')),
    '1467_in_interface': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'kw:interface', 'kv', 'kc'),
        ('decl', 'cchan:interface', 'kch', None), ('sendk', 'kch', 'kc', 'interface'),
        ('spawn', 'a', [('acc', 'krecv:interface', 'kch', 'w')]),
        ('acc', 'k:obj', 'kc', 'w'), ('await', 'a')),
    # #1722: a global declared by destructuring. A function writes it; a
    # lock among its names is a lock global (#1318); and a task may read a
    # name nobody writes while another name of the declaration is written.
    '1722_destructured_fn_write': _gcase(
        [[('ga', 'cell'), ('gn', 'int')]],
        ('spawn', 't', [('acc', 'g:fn', 'ga', 'w')]),
        ('acc', 'g:fn', 'ga', 'w'), ('await', 't')),
    '1722_destructured_lock_handle': _gcase(
        [[('gl', 'lock'), ('gn', 'int')]],
        ('decl', 'new', C, None), ('gstore', 'gl', C),
        ('spawn', 't', [('acc', 'g:lockfn', 'gl', 'w')]),
        ('acc', 'direct', C, 'w'), ('await', 't')),
    '1722_destructured_sibling': _gcase(
        [[('ga', 'cell'), ('gn', 'int'), ('gl', 'lock')]],
        ('spawn', 't', [('acc', 'g:int', 'gn', 'r'), ('acc', 'g:intfn', 'gn', 'r'),
                        ('acc', 'g:lockfn', 'gl', 'w')]),
        ('acc', 'g:fn', 'ga', 'w'), ('acc', 'g:guard', 'gl', 'w'), ('await', 't')),
    # #1725: the object behind a `val` global is read through a function
    # while another writes it; a task calls a method that writes the global.
    '1725_read_through_function': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:fn2', 'ga', 'r')]),
        ('acc', 'g:fn', 'ga', 'w'), ('await', 't')),
    '1725_method_on_global': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:method', 'ga', 'w')]),
        ('acc', 'g:fn', 'ga', 'r'), ('await', 't')),
    # #1755: a `drop` or a `copy` block is a call nothing names. A task that
    # ends or copies a value whose block touches a global, itself or in a
    # function it calls, touches the global.
    '1755_drop_in_task': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:drop', 'ga', 'w')]),
        ('acc', 'g:fn', 'ga', 'r'), ('await', 't')),
    '1755_copy_in_task': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:copy', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1755_drop_in_callee': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:dropfn', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1755_read_by_drop': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:drop', 'ga', 'r')]),
        ('acc', 'g:fn', 'ga', 'w'), ('await', 't')),
    '1755_written_by_drop_only': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:fn', 'ga', 'r')]),
        ('acc', 'g:drop', 'ga', 'w'), ('await', 't')),
    # #1756: a function given by name, declared after the function that
    # names it.
    '1756_function_declared_later': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:late', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    # #1763: a function value the task can see is that function.
    '1763_val_called': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:val', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_named_argument': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:namearg', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_val_argument_reads': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:valarg', 'ga', 'r')]),
        ('acc', 'g:fn', 'ga', 'w'), ('await', 't')),
    '1763_lambda_bound_before_task': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:outerlam', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_function_bound_before_task': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:outer', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    # #1763: a function value the task cannot follow, called by a task.
    '1763_unfollowed_list': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:ulist', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_field': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:ufield', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_global': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:uglobal', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_result': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:uresult', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_var': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:uvar', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_arg': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:uarg', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_callee': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:ucallee', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_lam': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:ulam', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '1763_unfollowed_reads_written': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:ulist', 'ga', 'r')]),
        ('acc', 'g:fn', 'ga', 'w'), ('await', 't')),
    # A field declared `threadsafe func` holds a function that writes under
    # the lock's guard: the task may call it, and nothing races.
    '1763_threadsafe_field_under_lock': _gcase(
        [[('gl', 'lock')]],
        ('spawn', 't', [('acc', 'g:tsfield', 'gl', 'w')]),
        ('acc', 'g:lockfn', 'gl', 'w'), ('await', 't')),
    # What a `threadsafe func` does to globals was not checked where the
    # value is made: a task may call it, and this one races (#2175).
    '1763_threadsafe_function_writes_global': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:tscell', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    # #2175: the same for each place the value is made, called by a task
    # that cannot follow it (a field, a global) and by the first thread
    # beside a task that reads the global.
    '2175_field_called_by_task': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:tshold', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '2175_global_called_by_task': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:tsglobal', 'ga', 'w')]),
        ('acc', 'g:direct', 'ga', 'r'), ('await', 't')),
    '2175_reads_written': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:tscell', 'ga', 'r')]),
        ('acc', 'g:fn', 'ga', 'w'), ('await', 't')),
    '2175_lambda_given_by_first_thread': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:tscell', 'ga', 'r')]),
        ('acc', 'g:tslam', 'ga', 'w'), ('await', 't')),
    '2175_val_given_by_first_thread': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:tshold', 'ga', 'r')]),
        ('acc', 'g:tsplain', 'ga', 'w'), ('await', 't')),
    # A task may call a `threadsafe func` that reads a global nobody
    # writes, and one that writes under a lock.
    '2175_reads_unwritten': _gcase(
        [[('ga', 'cell'), ('gl', 'lock')]],
        ('spawn', 't', [('acc', 'g:tscell', 'ga', 'r'), ('acc', 'g:tsglobal', 'ga', 'r'),
                        ('acc', 'g:tsfield', 'gl', 'w')]),
        ('acc', 'g:tsarg', 'ga', 'r'), ('acc', 'g:tslam', 'ga', 'r'), ('await', 't')),
    # The promise is about every thread: one made and called by the first
    # thread alone is rejected though nothing races.
    '2175_first_thread_alone': _gcase(
        [[('ga', 'cell')]],
        ('acc', 'g:tsarg', 'ga', 'w'), ('acc', 'g:tsval', 'ga', 'w')),
    # A lock global holds an object the first thread names, and a function
    # that writes it under the lock is called through a field: by the first
    # thread while a task writes the object, and by a task while the first
    # thread does (#1318 through a function value).
    '1763_lock_handle_through_field_first_thread': _gcase(
        [[('gl', 'lock')]],
        ('decl', 'new', 'gs1', None), ('gstore', 'gl', 'gs1'),
        ('spawn', 't', [('acc', 'direct', 'gs1', 'w')]),
        ('acc', 'g:pfield', 'gl', 'w'), ('await', 't')),
    '1763_lock_handle_through_threadsafe_field_in_task': _gcase(
        [[('gl', 'lock')]],
        ('decl', 'new', 'gs1', None), ('gstore', 'gl', 'gs1'),
        ('spawn', 't', [('acc', 'g:tsfield', 'gl', 'w')]),
        ('acc', 'direct', 'gs1', 'w'), ('await', 't')),
    # The first thread may call what it cannot follow.
    '1763_unfollowed_first_thread': _gcase(
        [[('ga', 'cell'), ('gl', 'lock')]],
        ('spawn', 't', [('acc', 'g:tsfield', 'gl', 'w')]),
        ('await', 't'), ('acc', 'g:ulist', 'ga', 'w')),
    # #1829: a captured `var` that holds an object, written through a
    # method, a method of a part, the method named through its type or an
    # interface method, by a task, by the code around it or by two turns.
    '1829_method_beside_read': _case(
        ('decl', 'vobj', 'pos', None),
        ('spawn', 't', [('acc', 'vo:method', 'pos', 'w')]),
        ('acc', 'vo:method', 'pos', 'r'), ('await', 't')),
    '1829_starter_method_writes': _case(
        ('decl', 'vobj', 'pos', None),
        ('spawn', 't', [('acc', 'vo:method', 'pos', 'r')]),
        ('acc', 'vo:method', 'pos', 'w'), ('await', 't')),
    '1829_two_tasks': _case(
        ('decl', 'vobj', 'pos', None),
        ('spawn', 'a', [('acc', 'vo:part', 'pos', 'w')]),
        ('spawn', 'b', [('acc', 'vo:static', 'pos', 'w')]),
        ('await', 'a'), ('await', 'b'), ('acc', 'vo:field', 'pos', 'r')),
    '1829_two_turns': _case(
        ('decl', 'vobj', 'pos', None),
        ('loop', [('spawn', None, [('acc', 'vo:method', 'pos', 'w')])])),
    '1829_interface_value': _case(
        ('decl', 'viface', 'pos', None),
        ('spawn', 't', [('acc', 'vo:iface', 'pos', 'w')]),
        ('acc', 'vo:iface', 'pos', 'r'), ('await', 't')),
    '1829_awaited_then_read': _case(
        ('decl', 'vobj', 'pos', None), ('decl', 'viface', 'meter', None),
        ('spawn', 't', [('acc', 'vo:method', 'pos', 'w'), ('acc', 'vo:iface', 'meter', 'r')]),
        ('acc', 'vo:iface', 'meter', 'r'), ('await', 't'),
        ('acc', 'vo:static', 'pos', 'w'), ('acc', 'vo:part', 'pos', 'r')),
    # #2168: a place in an object reached through a handle in a field,
    # written by a `var` parameter, one step further in, by a method of a
    # part or of a list, by the code beside a task or by the task.
    '2168_var_argument': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r')]),
        ('acc', 'field', 'mine', 'w', 'arg'), ('await', 't')),
    '2168_deeper_assignment': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r', 'deep')]),
        ('acc', 'field', 'mine', 'w', 'deep'), ('await', 't')),
    '2168_element_assignment': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r', 'item')]),
        ('acc', 'field', 'mine', 'w', 'item'), ('await', 't')),
    '2168_deeper_var_argument': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r')]),
        ('acc', 'field', 'mine', 'w', 'deeparg'), ('acc', 'field', 'mine', 'w', 'itemarg'),
        ('await', 't')),
    '2168_task_var_argument': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'w', 'arg')]),
        ('acc', 'field', 'mine', 'r'), ('await', 't')),
    '2168_task_capture_var_argument': _case(
        ('decl', 'new', C, None), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'direct', C, 'w', 'arg')]),
        ('acc', 'field', 'mine', 'r'), ('await', 't')),
    '2168_part_method': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r')]),
        ('acc', 'field', 'mine', 'w', 'part'), ('await', 't')),
    '2168_list_method': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'list', 'cells', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r', 'item')]),
        ('acc', 'elem', 'cells', 'w', 'push'), ('await', 't')),
    '2168_task_type_named_method': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'w', 'static')]),
        ('acc', 'field', 'mine', 'r', 'deep'), ('await', 't')),
    '2168_alias_part_method': _case(
        ('decl', 'new', C, None), ('decl', 'alias', 'twin', C),
        ('spawn', 't', [('acc', 'direct', C, 'w', 'part')]),
        ('acc', 'direct', 'twin', 'r'), ('await', 't')),
    '2168_starter_alias_part_method': _case(
        ('decl', 'new', C, None), ('decl', 'alias', 'twin', C),
        ('spawn', 't', [('acc', 'direct', C, 'r')]),
        ('acc', 'direct', 'twin', 'w', 'static'), ('await', 't')),
    '2168_two_turns_part_method': _case(
        ('decl', 'new', C, None),
        ('loop', [('spawn', None, [('acc', 'direct', C, 'w', 'part')])])),
    '2168_awaited_then_written': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C), ('decl', 'vholder', 'mine', C),
        ('spawn', 't', [('acc', 'field', 'box', 'r', 'deep')]),
        ('acc', 'field', 'mine', 'r', 'item'), ('await', 't'),
        ('acc', 'field', 'mine', 'w', 'arg'), ('acc', 'field', 'mine', 'w', 'part'),
        ('acc', 'field', 'mine', 'w', 'push')),
    # #1830: the turns of a parallel `for` are two threads that hold the
    # same bindings. A method that writes, a function given the handle, a
    # second binding, a handle taken from a field, the loop variable over a
    # list that holds one handle twice, a lock each turn makes for itself,
    # two locks around one object;
    '1830_turn_method': _case(
        ('decl', 'new', C, None),
        ('pfor', [('acc', 'method', C, 'w')])),
    '1830_turn_call': _case(
        ('decl', 'new', C, None),
        ('pfor', [('acc', 'touch', C, 'w')])),
    '1830_turn_alias': _case(
        ('decl', 'new', C, None),
        ('pfor', [('decl', 'alias', 'again', C), ('acc', 'direct', 'again', 'w')])),
    '1830_turn_field': _case(
        ('decl', 'new', C, None), ('decl', 'holder', 'box', C),
        ('pfor', [('acc', 'take', 'box', 'w')])),
    '1830_turn_element': _case(
        ('decl', 'new', C, None), ('decl', 'pair', 'both', C),
        ('pfor', [('acc', 'method', 'each', 'w')], 'both', 'each')),
    '1830_turn_own_lock': _case(
        ('decl', 'new', C, None),
        ('pfor', [('decl', 'mutexof', 'lock', C), ('acc', 'guard', 'lock', 'w')])),
    '1830_turn_two_locks': _case(
        ('decl', 'new', C, None), ('decl', 'mutexof', 'one', C), ('decl', 'mutexh', 'two', C),
        ('pfor', [('acc', 'guard', 'one', 'w'), ('acc', 'gheld', 'two', 'r')])),
    # a task of a turn writes a `var` every turn's task writes; and a task
    # a turn leaves running reads on after the loop.
    '1830_turn_task_var': _case(
        ('decl', 'var', 'count', None),
        ('pfor', [('spawn', 't', [('acc', 'var', 'count', 'w')]), ('await', 't')])),
    '1830_turn_task_left': _case(
        ('decl', 'new', C, None),
        ('pfor', [('spawn', None, [('acc', 'method', C, 'r')])]),
        ('acc', 'method', C, 'w')),
    # No race, and accepted: turns that only read, turns that write an
    # object of their own, turns under one lock declared outside the loop.
    '1830_turn_readers': _case(
        ('decl', 'new', C, None),
        ('pfor', [('acc', 'method', C, 'r'), ('acc', 'look', C, 'r'),
                  ('decl', 'alias', 'again', C), ('acc', 'direct', 'again', 'r')]),
        ('acc', 'method', C, 'w')),
    '1830_turn_own_object': _case(
        ('decl', 'new', C, None),
        ('pfor', [('decl', 'new', 'mine', None), ('acc', 'method', 'mine', 'w'),
                  ('acc', 'touch', 'mine', 'w'), ('acc', 'direct', C, 'r')])),
    '1830_turn_one_lock': _case(
        ('decl', 'mutex', 'lock', None),
        ('pfor', [('acc', 'guard', 'lock', 'w'), ('acc', 'locked', 'lock', 'w')])),
    # #1731, closed by #3664: a function given the handle a global holds
    # writes through it, which is a write of the global.
    '1731_global_handle_argument': _gcase(
        [[('ga', 'cell')]],
        ('spawn', 't', [('acc', 'g:arg', 'ga', 'w')]),
        ('acc', 'g:arg', 'ga', 'w'), ('await', 't')),
    # One thread: a task makes its own, returns it, and the thread that
    # awaits it uses it; a channel and a lock that stay where they are.
    '1467_one_thread': _case(
        ('decl', 'counter', 'kc', None), ('decl', 'cchan:obj', 'kch', None),
        ('decl', 'cmutex:obj', 'km', 'kc'),
        ('sendk', 'kch', 'kc', 'obj'), ('acc', 'krecv:obj', 'kch', 'w'),
        ('spawnr', 'a', [('decl', 'counter', 'kr', None)], 'kr'),
        ('acc', 'kguard:obj', 'km', 'w'),
        ('awaitr', 'a', 'kg'), ('acc', 'k:obj', 'kg', 'w'), ('acc', 'k:obj', 'kc', 'w')),
    # #1763: the task also calls the closure its own value holds. No other
    # thread has the value, so nothing races, and the rule rejects it: the
    # field is a plain `func`, and the task does not see what it holds.
    '1763_task_calls_own_closure': _case(
        ('decl', 'counter', 'kc', None),
        ('spawnr', 'a', [('decl', 'counter', 'kr', None), ('acc', 'k:obj', 'kr', 'w')], 'kr'),
        ('awaitr', 'a', 'kg'), ('acc', 'k:obj', 'kg', 'w'), ('acc', 'k:obj', 'kc', 'w')),
}

# ---------------------------------------------------------------- oracle

def DEFAULT_BUILD():
    """`--default`: the program has no `//iron:borrow` and is checked with
    `--borrow-check=off`: what a build without the checker rejects."""
    return os.environ.get('THREAD_FUZZ_DEFAULT') == '1'


def check(ironc, path):
    """'accept', 'reject', 'other' or 'ELIDE', and the first error line.
    'ELIDE': the check with the standard library bodies the program cannot
    reach left out (the default, #1288) says other than the whole one."""
    mode = ['--borrow-check=off' if DEFAULT_BUILD() else '--borrow-check=on']
    p = subprocess.run([ironc, 'check'] + mode + [path], capture_output=True,
                       text=True, timeout=120)
    whole = subprocess.run([ironc, 'check'] + mode + [path], capture_output=True,
                           text=True, timeout=120,
                           env=dict(os.environ, IRON_STDLIB_WHOLE='1'))
    if (whole.returncode, whole.stdout, whole.stderr) != (p.returncode, p.stdout, p.stderr):
        return 'ELIDE', (p.stdout + p.stderr)[:300]
    text = p.stdout + p.stderr
    errs = [ln for ln in text.split('\n') if ln.startswith('error')]
    # (E0208: a parallel `for` body writes what is declared outside it)
    rules = ('E0379', 'E0380', 'E0387', 'E0208')
    if any(r in e for e in errs for r in rules):
        return 'reject', next(e for e in errs if any(r in e for r in rules))
    if errs or p.returncode != 0:
        return 'other', (errs or [text.strip().split('\n')[-1]])[0]
    return 'accept', ''


def classify(ironc, outdir, name, prog):
    src, lines = tm.render(prog)
    if DEFAULT_BUILD():
        # (a comment in its place: the lines stay where they were)
        assert src.count('//iron:borrow\nfunc main() {') == 1
        src = src.replace('//iron:borrow\nfunc main() {', '-- no marker\nfunc main() {')
    path = os.path.join(outdir, name + '.iron')
    with open(path, 'w') as f:
        f.write(src)
    run = tm.Run(*tm.model_view(prog, lines))
    if run.stuck:
        return {'status': 'stuck', 'path': path}
    racy = tm.races(prog, lines, turns=DEFAULT_BUILD())
    got, why = check(ironc, path)
    said, said_why = tm.verdict(prog, lines)
    narrow = None
    if DEFAULT_BUILD() and prog.turn_globals:
        # The rule of a marked program for a global is not the one of this
        # build (#2325): what is left of the program is judged as before,
        # and its globals by the rule for the turns.
        said, said_why = tm.verdict(tm.turn_strip(prog), lines)
        narrow = tm.turn_default_verdict(prog, lines)
        if narrow:
            said, said_why = 'reject', narrow
    res = {'path': path, 'checker': got, 'why': why, 'races': racy, 'model': said,
           'model_why': said_why}
    if DEFAULT_BUILD():
        # Only the turns are compared: a race between two of them is
        # rejected, and nothing is rejected that the marked program is not.
        if got in ('other', 'ELIDE'):
            res['status'] = got
        elif got == 'accept':
            # The other thread checks are those of the checked modes: a
            # handle kept past its guard by a function given the lock, and
            # a captured value whose type hides what it holds.
            known = [r for r in racy if any(f == 'slip' or f.startswith('k:')
                                            for f in r[2].split(' ')[0].split('/'))]
            # ... and a loop whose turns a lock could order.
            rest = [r for r in racy if r not in known]
            if prog.turn_globals and not narrow and tm.turn_gap(prog, lines, rest):
                rest = []
            res['status'] = 'ok' if not racy else 'gap' if not rest else 'MISSED'
        elif prog.turn_globals and not racy and said != 'reject' and 'E0380' in why:
            res['status'] = 'NARROW'
        else:
            res['status'] = 'ok' if racy or said == 'reject' else 'strict'
        return res
    single = None
    if prog.globals and prog.split and not tm.receivers() and got in ('accept', 'reject'):
        # the same program, each global declared on its own
        other = os.path.join(outdir, name + '_single.iron')
        with open(other, 'w') as f:
            f.write(tm.render(prog.like(split=False))[0])
        single = check(ironc, other)
        if single[0] == got:
            os.remove(other)
    if single and single[0] != got:
        res['status'] = 'SPLIT'
        res['why'] = f'destructured: {got} {why}; one by one: {single[0]} {single[1]}'
    elif got in ('other', 'ELIDE'):
        res['status'] = got
    elif got == 'accept' and racy:
        # the documented rule accepts it too: a gap the manual lists
        res['status'] = 'gap' if said == 'accept' else 'MISSED'
    elif got == 'accept':
        res['status'] = 'ok' if said == 'accept' else 'loose'
    elif racy:
        res['status'] = 'ok'
    else:
        res['status'] = 'ok' if said == 'reject' else 'strict'
    return res


def shrink(ironc, outdir, name, prog, want):
    """Removes statements while the result stays WANT."""
    def variants(body):
        for i, s in enumerate(body):
            yield body[:i] + body[i + 1:]
            if s[0] in ('loop', 'if0'):
                yield body[:i] + list(s[1]) + body[i + 1:]
            if s[0] in ('loop', 'if0', 'pfor'):
                for v in variants(s[1]):
                    yield body[:i] + [(s[0], v) + tuple(s[2:])] + body[i + 1:]
            if s[0] == 'spawn':
                for v in variants(s[2]):
                    yield body[:i] + [('spawn', s[1], v)] + body[i + 1:]

    best = prog
    changed = True
    while changed:
        changed = False
        for v in variants(best.body):
            cand = prog.like(v)
            try:
                r = classify(ironc, outdir, name + '_try', cand)
            except Exception:
                continue
            if r['status'] == want:
                best, changed = cand, True
                break
    classify(ironc, outdir, name + '_reduced', best)
    return best


def _stem(handles, closures, globals_=False, blocks=False, values=False, deep=False,
          objects=False, unfollowed=False, places=False, parallel=False):
    return ('n' if DEFAULT_BUILD() else '') + \
        ('q' if os.environ.get('THREAD_FUZZ_TURNS') == '1' else '') + \
        ('r' if RENAMED() else '') + ('y' if os.environ.get('THREAD_FUZZ_OWNED') == '1' else '') + ('m' if tm.made() else '') + ('w' if tm.wrapped() else '') + ('l' if tm.started() else '') + ('j' if tm.joined() else '') + \
        ('x' if os.environ.get('THREAD_FUZZ_TAKES') == '1' else '') + \
        ('e' if tm.lent() else '') + ('c' if tm.receivers() else '') + \
        ('s' if os.environ.get('THREAD_FUZZ_PROMISED') == '1' else '') + \
        ('f' if parallel else '') + ('p' if places else '') + ('u' if unfollowed else '') + ('o' if objects else '') + ('d' if deep else '') + ('v' if values else '') + ('b' if blocks else '') + ('g' if globals_ else '') + ('k' if closures else '') + \
        ('h' if handles else 't')


def _job(a):
    ironc, outdir, seed, handles, closures, globals_, blocks, values, deep, objects, unfollowed, places, parallel = a
    prog = generate(seed, handles, closures, globals_, blocks, values, deep, objects, unfollowed,
                    places, parallel)
    try:
        res = classify(ironc, outdir,
                       f"{_stem(handles, closures, globals_, blocks, values, deep, objects, unfollowed, places, parallel)}{seed}", prog)
    except Exception as e:  # a generator fault: a name out of scope
        res = {'status': 'other', 'why': f'model: {e!r}', 'path': ''}
    res['seed'] = seed
    res['tags'] = prog.tags
    return res


def run(ironc, outdir, seeds, jobs=1, reduce=False, quiet=False, handles=False, closures=False,
        globals_=False, blocks=False, values=False, deep=False, objects=False, unfollowed=False,
        places=False, parallel=False):
    os.makedirs(outdir, exist_ok=True)
    work = [(ironc, outdir, s, handles, closures, globals_, blocks, values, deep, objects, unfollowed,
             places, parallel)
            for s in seeds]
    if jobs > 1:
        from concurrent.futures import ProcessPoolExecutor
        results = list(ProcessPoolExecutor(jobs).map(_job, work, chunksize=8))
    else:
        results = [_job(w) for w in work]
    import json
    with open(os.path.join(outdir, 'thread_results.jsonl'), 'a', encoding='utf-8') as log:
        for r in results:
            log.write(json.dumps(r) + '\n')
    tot = {}
    groups = {}
    for r in results:
        tot[r['status']] = tot.get(r['status'], 0) + 1
        if r['status'] in ('MISSED', 'ELIDE', 'SPLIT', 'NARROW', 'strict', 'loose', 'other', 'gap'):
            import re
            sig = (r['status'], ', '.join(sorted({h for _, _, h in r.get('races', [])}))
                   or re.sub(r' at line \d+', '', r.get('model_why', ''))
                   or re.sub(r'`[^`]*`', '`_`', r.get('why', ''))[:150])
            groups.setdefault(sig, []).append(r['seed'])
        if r['status'] not in ('MISSED', 'ELIDE', 'SPLIT', 'NARROW', 'other'):
            if r.get('path') and os.path.exists(r['path']):
                os.remove(r['path'])
        elif r['status'] in ('MISSED', 'SPLIT') and reduce:
            shrink(ironc, outdir,
                   f"{_stem(handles, closures, globals_, blocks, values, deep, objects, unfollowed, places, parallel)}{r['seed']}",
                   generate(r['seed'], handles, closures, globals_, blocks, values, deep, objects,
                            unfollowed, places, parallel),
                   r['status'])
    for (status, sig), seeds in sorted(groups.items(), key=lambda kv: (kv[0][0], -len(kv[1]))):
        if status not in ('MISSED', 'ELIDE', 'SPLIT', 'NARROW') and quiet:
            continue
        print(f'{status} x{len(seeds)} (seeds {", ".join(map(str, seeds[:4]))}): {sig}',
              flush=True)
    print('threads' + (', globals through function values' if values else '') +
          (', globals through function values that are not followed' if unfollowed else '') +
          (', globals through `threadsafe func` values'
           if os.environ.get('THREAD_FUZZ_PROMISED') == '1' else '') +
          (', globals through blocks of deep types' if deep else
           ', globals through blocks' if blocks else ', globals' if globals_ and not values and not unfollowed else '') +
          (', values that hide state' if closures else '') +
          (', `var` objects' if objects else '') +
          (', places in an object' if places else '') +
          (', a parallel `for`' if parallel else '') +
          (' in a lambda or a task' if parallel and tm.wrapped() else '') +
          (', globals the turns use through functions'
           if os.environ.get('THREAD_FUZZ_TURNS') == '1' else '') +
          (', written under another name' if RENAMED() else '') +
          (', own elements of a global list'
           if os.environ.get('THREAD_FUZZ_OWNED') == '1' else '') +
          (', lists that a map holds' if tm.mapped() else '') +
          (', cells made by a function' if tm.made() else '') +
          (', tasks started by a lambda' if tm.started() else '') +
          (', callees that wait for a task' if tm.joined() else '') +
          (', cells that are maps' if tm.receivers() else '') +
          (', no marker and --borrow-check=off' if DEFAULT_BUILD() else '') +
          (' (shared handles): ' if handles else ': ') + ', '.join(f'{k} {v}' for k, v in sorted(tot.items())), flush=True)
    return results, tot


# Stored cases the checker is documented to accept though they race.
# Stored cases with no race: what the rule accepts must stay accepted.
# Stored cases with no race that the rule rejects as it is written.
REJECTED_NO_RACE = {'1763_task_calls_own_closure', '2175_first_thread_alone'}
NO_RACE = {'1467_one_thread', 'stored_field_ordered', 'stored_global_ordered', '1408_workers_send_new',
           '1505_receiver_beside_new_send', '1505_new_send_after_handle', '1318_readers', '1318_distinct_holders', '1318_signal_then_other_object',
           '1324_lock_holds_holder', '1343_lock_twice', '1722_destructured_sibling',
           '1829_awaited_then_read', '1763_threadsafe_field_under_lock',
           '1763_unfollowed_first_thread', '2168_awaited_then_written', '1830_turn_readers',
           '1830_turn_own_object', '1830_turn_one_lock', '2175_reads_unwritten'}
GAPS = {}


def cases(ironc, outdir, handles=False):
    from function_type_probe import rejects_missing_return
    os.makedirs(outdir, exist_ok=True)
    bad = int(not handles and not rejects_missing_return(ironc, outdir, tm.PRELUDE + tm.HELPERS['look']))
    for name, prog in CASES.items():
        if handles:
            prog = prog.like(handles=True)
        r = classify(ironc, outdir, ('hcase_' if handles else 'case_') + name, prog)
        racy = bool(r.get('races'))
        line = f"case {name}{' (shared handles)' if handles else ''}: checker {r.get('checker')}, model {'race' if racy else 'no race'}"
        if racy == (name in NO_RACE or name in REJECTED_NO_RACE):
            bad += 1
            line += ('  <- the model finds a race in a case stored as having none' if racy
                     else '  <- the model no longer finds the race of this case')
        elif name in NO_RACE and r['status'] != 'ok':
            bad += 1
            line += f"  <- {r['status']}"
        elif name in REJECTED_NO_RACE and (r['status'] != 'ok' or r.get('checker') != 'reject'):
            bad += 1
            line += f"  <- {r['status']}: the rule as written rejects this case"
        elif r['status'] == 'gap' and name in GAPS:
            line += f'  <- a gap that is listed ({GAPS[name]})'
        elif r['status'] != 'ok':
            bad += 1
            line += f"  <- {r['status']}"
        print(line, flush=True)
    return bad


# The seeds of `suite`, one group to a line, in the order they run: the
# THREAD_FUZZ_* variables the group sets (every other one is unset while it
# runs), the writing passed to `run`, the last seed (the first is 1) and what
# fails the group. `plain`: a MISSED, ELIDE or loose program, or more than 20
# `other`; `split`: those and a SPLIT; `unmarked` (no marker and
# `--borrow-check=off`, #2216): those of `plain` but loose, which a build
# without the checker is allowed; `private`: the same, for programs the checker follows
# further than the model's statement of the rule (a box that holds new
# objects and keeps them is a private object, 6.9.8). A new group goes at the end of this list; when
# `thread_fuzz.py parts` then reports more parts, the count in
# CMakeLists.txt (IRON_THREAD_FUZZ_PARTS) is raised with it (#2452).
SUITE_ENV = ('TAKES', 'PROMISED', 'ELEMENTS', 'TWINS', 'SECOND', 'VIEWS', 'DEFAULT', 'MADE', 'WRAPPED',
             'TURNS', 'POINTERS', 'STARTED', 'LENT', 'RECEIVERS', 'BOXED', 'HIDDEN', 'OWNED')
SUITE = [
    ((), {}, 400, 'plain'),
    ((), {'handles': True}, 400, 'plain'),
    ((), {'closures': True}, 200, 'plain'),
    ((), {'handles': True, 'closures': True}, 200, 'plain'),
    ((), {'globals_': True}, 200, 'split'),
    ((), {'handles': True, 'globals_': True}, 200, 'split'),
    ((), {'globals_': True, 'blocks': True}, 200, 'split'),
    ((), {'handles': True, 'globals_': True, 'blocks': True}, 200, 'split'),
    ((), {'globals_': True, 'blocks': True, 'deep': True}, 200, 'split'),
    ((), {'handles': True, 'globals_': True, 'blocks': True, 'deep': True}, 200, 'split'),
    ((), {'values': True}, 200, 'split'),
    ((), {'handles': True, 'values': True}, 200, 'split'),
    ((), {'unfollowed': True}, 200, 'split'),
    ((), {'handles': True, 'unfollowed': True}, 200, 'split'),
    ((), {'objects': True}, 400, 'plain'),
    ((), {'handles': True, 'objects': True}, 400, 'plain'),
    ((), {'closures': True, 'objects': True}, 400, 'plain'),
    (('TAKES',), {}, 200, 'plain'),
    (('TAKES',), {'closures': True}, 100, 'plain'),
    (('PROMISED',), {}, 200, 'split'),
    (('PROMISED',), {'handles': True}, 200, 'split'),
    ((), {'places': True}, 400, 'plain'),
    ((), {'handles': True, 'places': True}, 400, 'plain'),
    ((), {'parallel': True}, 300, 'plain'),
    ((), {'handles': True, 'parallel': True}, 300, 'plain'),
    (('ELEMENTS',), {}, 300, 'plain'),
    (('ELEMENTS',), {'parallel': True}, 300, 'plain'),
    (('ELEMENTS',), {'handles': True, 'parallel': True}, 300, 'plain'),
    # #2305: the loop in a function given one list under two names.
    (('ELEMENTS', 'TWINS'), {}, 300, 'plain'),
    (('ELEMENTS', 'TWINS'), {'parallel': True}, 300, 'plain'),
    (('ELEMENTS', 'TWINS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #2429: the same in a default build with two handles to one object.
    (('ELEMENTS', 'TWINS', 'SECOND', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #2323: views of those lists, marked and not.
    (('VIEWS',), {}, 300, 'plain'),
    (('VIEWS',), {'parallel': True}, 300, 'plain'),
    (('VIEWS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #2216: the same programs with no marker and `--borrow-check=off`.
    (('DEFAULT',), {'parallel': True}, 300, 'unmarked'),
    (('DEFAULT',), {'handles': True, 'parallel': True}, 300, 'unmarked'),
    # #2214: new objects made by a function.
    (('MADE',), {}, 300, 'plain'),
    (('MADE',), {'parallel': True}, 300, 'plain'),
    # #2301: the loop in a lambda or in a task, marked and not.
    (('WRAPPED',), {'parallel': True}, 300, 'plain'),
    (('DEFAULT', 'WRAPPED'), {'parallel': True}, 300, 'unmarked'),
    # #2325: globals the turns of a parallel `for` use through functions.
    (('TURNS',), {'parallel': True}, 300, 'plain'),
    (('TURNS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    (('TURNS', 'DEFAULT', 'WRAPPED'), {'parallel': True}, 300, 'unmarked'),
    # #3788: the function a turn runs writes the global under another name.
    (('RENAMED', 'TURNS'), {'parallel': True}, 300, 'plain'),
    (('RENAMED', 'TURNS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #2329: a list under a second name: a pointer, a row in place.
    (('POINTERS',), {}, 300, 'plain'),
    (('POINTERS',), {'parallel': True}, 300, 'plain'),
    (('POINTERS', 'ELEMENTS'), {'handles': True, 'parallel': True}, 300, 'plain'),
    (('POINTERS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #2353: a task with no handle started through a lambda.
    (('STARTED',), {}, 400, 'plain'),
    (('STARTED',), {'handles': True}, 300, 'plain'),
    (('STARTED',), {'closures': True}, 300, 'plain'),
    (('STARTED',), {'objects': True}, 300, 'plain'),
    (('STARTED',), {'parallel': True}, 300, 'plain'),
    (('STARTED', 'WRAPPED'), {'parallel': True}, 300, 'plain'),
    # #2410: a `var` object held in a list or a map and reached as what
    # `get` lends of it.
    (('LENT',), {'objects': True}, 200, 'plain'),
    (('LENT',), {'closures': True, 'objects': True}, 100, 'plain'),
    (('LENT',), {'objects': True, 'parallel': True}, 200, 'plain'),
    (('LENT', 'DEFAULT'), {'objects': True, 'parallel': True}, 300, 'unmarked'),
    # and a global a turn changes the same way, through functions (#2325)
    (('LENT', 'TURNS'), {'parallel': True}, 300, 'plain'),
    (('LENT', 'TURNS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # and the turn's own element of a list that lends its elements
    (('LENT', 'ELEMENTS'), {'parallel': True}, 300, 'plain'),
    (('LENT', 'ELEMENTS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #2453: what changes the object is a call of a method.
    (('RECEIVERS',), {}, 300, 'plain'),
    (('RECEIVERS',), {'handles': True, 'globals_': True}, 300, 'plain'),
    (('RECEIVERS',), {'globals_': True, 'blocks': True}, 200, 'plain'),
    (('RECEIVERS',), {'parallel': True}, 300, 'plain'),
    (('RECEIVERS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    (('RECEIVERS', 'TURNS', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #3700: a lock reached through a `shared` handle to the object it is in.
    (('BOXED',), {}, 250, 'private'),
    (('BOXED',), {'objects': True}, 250, 'private'),
    # #3702: the same, given as a `threadsafe func` that captured the handle.
    (('BOXED', 'HIDDEN'), {}, 250, 'private'),
    (('BOXED', 'HIDDEN'), {'objects': True}, 250, 'private'),
    # #3284: a turn's own element of a list global, beside every other use.
    (('OWNED',), {}, 400, 'plain'),
    (('OWNED', 'TURNS'), {'parallel': True}, 300, 'plain'),
    (('OWNED', 'WRAPPED'), {'parallel': True}, 200, 'plain'),
    # #2575: a turn's own element of a list that is the value of a map.
    (('LENT', 'ELEMENTS', 'MAPPED'), {'parallel': True}, 300, 'plain'),
    (('LENT', 'ELEMENTS', 'MAPPED', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
    # #1840: what is given a handle uses it in a task it waits for.
    (('JOINED',), {}, 400, 'plain'),
    (('JOINED',), {'handles': True}, 300, 'plain'),
    (('JOINED',), {'parallel': True}, 300, 'plain'),
    (('JOINED', 'DEFAULT'), {'parallel': True}, 300, 'unmarked'),
]
SUITE_ENV += ('RENAMED',)
# A part of `suite` holds at most this many seeds: about 30 s on an
# unsanitized Linux build and an estimated 400 s on the sanitized macOS job,
# whose limit is 900 s (#2452).
PART_SEEDS = 2000
SUITE_ENV += ('MAPPED', 'JOINED')


def group_name(group):
    env, kwargs, _, _ = group
    return '+'.join([e.lower() for e in env] + [k.rstrip('_') for k in kwargs]) or 'plain'


def group_failed(pred, tot):
    if tot.get('MISSED') or tot.get('ELIDE') or tot.get('NARROW') or tot.get('other', 0) > 20:
        return True
    if pred not in ('unmarked', 'private') and tot.get('loose'):
        return True
    return pred == 'split' and bool(tot.get('SPLIT'))


def run_group(ironc, outdir, group, jobs):
    env, kwargs, last, pred = group
    saved = {e: os.environ.get('THREAD_FUZZ_' + e) for e in SUITE_ENV}
    try:
        for e in SUITE_ENV:
            if e in env:
                os.environ['THREAD_FUZZ_' + e] = '1'
            else:
                os.environ.pop('THREAD_FUZZ_' + e, None)
        _, tot = run(ironc, outdir, range(1, last + 1), jobs, **kwargs)
    finally:
        for e, v in saved.items():
            if v is None:
                os.environ.pop('THREAD_FUZZ_' + e, None)
            else:
                os.environ['THREAD_FUZZ_' + e] = v
    return group_failed(pred, tot)


def parts():
    """The groups of SUITE in order, cut into parts of at most PART_SEEDS
    seeds. Part 0 of `suite --part` is the stored cases; part K (1 to N) is
    parts()[K - 1]."""
    out, cur, n = [], [], 0
    for g in SUITE:
        if cur and n + g[2] > PART_SEEDS:
            out.append(cur)
            cur, n = [], 0
        cur.append(g)
        n += g[2]
    if cur:
        out.append(cur)
    return out


def check_parts(expected):
    ps = parts()
    bad = 0
    names = [group_name(g) for g in SUITE]
    for name in sorted({x for x in names if names.count(x) > 1}):
        print(f'thread_fuzz parts: two groups are named {name}', flush=True)
        bad += 1
    placed = [group_name(g) for p in ps for g in p]
    if sorted(placed) != sorted(names):
        print('thread_fuzz parts: the parts do not hold each group once', flush=True)
        bad += 1
    print('part 0: the stored cases, plain and with shared handles')
    for i, p in enumerate(ps, 1):
        seeds = sum(g[2] for g in p)
        print(f'part {i}: {seeds} seeds, {len(p)} groups: {", ".join(group_name(g) for g in p)}')
        if seeds > PART_SEEDS:
            print(f'thread_fuzz parts: part {i} has {seeds} seeds, more than {PART_SEEDS}; '
                  'split its group', flush=True)
            bad += 1
    if expected is not None and expected != len(ps):
        print(f'thread_fuzz parts: the suite has {len(ps)} seed parts and CMakeLists.txt '
              f'registers {expected}: raise IRON_THREAD_FUZZ_PARTS in CMakeLists.txt to '
              f'{len(ps)}', flush=True)
        bad += 1
    if bad:
        return 1
    print(f'{sum(g[2] for g in SUITE)} seeds in {len(SUITE)} groups, {len(ps)} seed parts')
    print('thread_fuzz parts OK', flush=True)
    return 0


def suite(ironc, outdir, jobs, which):
    """Runs the parts listed in `which` (0 is the stored cases)."""
    bad = 0
    ps = parts()
    for k in which:
        if k == 0:
            bad += cases(ironc, outdir) + cases(ironc, outdir, True)
        else:
            for g in ps[k - 1]:
                bad += run_group(ironc, outdir, g, jobs)
    return 1 if bad else 0


def main(argv):
    if '--takes' in argv:
        os.environ['THREAD_FUZZ_TAKES'] = '1'
    if '--receivers' in argv:
        os.environ['THREAD_FUZZ_RECEIVERS'] = '1'
    if '--boxed' in argv:
        os.environ['THREAD_FUZZ_BOXED'] = '1'
    if '--hidden' in argv:
        os.environ['THREAD_FUZZ_BOXED'] = os.environ['THREAD_FUZZ_HIDDEN'] = '1'
    if '--lent' in argv:
        os.environ['THREAD_FUZZ_LENT'] = '1'
    if '--mapped' in argv:
        os.environ['THREAD_FUZZ_MAPPED'] = '1'
    if '--promised' in argv:
        os.environ['THREAD_FUZZ_PROMISED'] = '1'
    if '--elements' in argv:
        os.environ['THREAD_FUZZ_ELEMENTS'] = '1'
    if '--twins' in argv:
        os.environ['THREAD_FUZZ_TWINS'] = '1'
        os.environ['THREAD_FUZZ_ELEMENTS'] = '1'
    if '--second' in argv:
        os.environ['THREAD_FUZZ_SECOND'] = '1'
        os.environ['THREAD_FUZZ_TWINS'] = '1'
        os.environ['THREAD_FUZZ_ELEMENTS'] = '1'
    if '--views' in argv:
        os.environ['THREAD_FUZZ_VIEWS'] = '1'
    if '--pointers' in argv:
        os.environ['THREAD_FUZZ_POINTERS'] = '1'
    if '--default' in argv:
        os.environ['THREAD_FUZZ_DEFAULT'] = '1'
    if '--turns' in argv:
        os.environ['THREAD_FUZZ_TURNS'] = '1'
    if '--renamed' in argv:
        os.environ['THREAD_FUZZ_RENAMED'] = '1'
    if '--owned' in argv:
        os.environ['THREAD_FUZZ_OWNED'] = '1'
    if '--made' in argv:
        os.environ['THREAD_FUZZ_MADE'] = '1'
    if '--wrapped' in argv:
        os.environ['THREAD_FUZZ_WRAPPED'] = '1'
    if '--joined' in argv:
        os.environ['THREAD_FUZZ_JOINED'] = '1'
    if '--started' in argv:
        os.environ['THREAD_FUZZ_STARTED'] = '1'
    handles = '--handles' in argv
    closures = '--closures' in argv
    globals_ = '--globals' in argv
    blocks = '--blocks' in argv
    values = '--values' in argv
    deep = '--deep' in argv
    objects = '--objects' in argv
    unfollowed = '--unfollowed' in argv
    places = '--places' in argv
    parallel = '--parallel' in argv
    if len(argv) >= 3 and argv[1] == 'show':
        prog = generate(int(argv[2]), handles, closures, globals_, blocks, values, deep, objects,
                        unfollowed, places, parallel)
        print(tm.render(prog.like(split='--single' not in argv))[0])
        return 0
    if len(argv) >= 2 and argv[1] == 'parts':
        return check_parts(int(argv[2]) if len(argv) >= 3 else None)
    if len(argv) < 4:
        print(__doc__)
        return 2
    mode, ironc, outdir = argv[1], os.path.abspath(argv[2]), argv[3]
    jobs = next((int(a[2:]) for a in argv if a.startswith('-j')), 1)
    if mode == 'cases':
        return 1 if cases(ironc, outdir) + cases(ironc, outdir, True) else 0
    if mode == 'suite':
        part = next((argv[i + 1] for i, a in enumerate(argv[:-1]) if a == '--part'), None)
        if part is None:
            return suite(ironc, outdir, jobs, range(len(parts()) + 1))
        k, n = (int(x) for x in part.split('/'))
        count = len(parts())
        if n != count or not 0 <= k <= n:
            print(f'thread_fuzz: --part {part} does not match the suite, which has {count} seed '
                  f'parts (0 is the stored cases, 1 to {count} the seeds): '
                  f'raise IRON_THREAD_FUZZ_PARTS in CMakeLists.txt to {count}', flush=True)
            return 2
        return suite(ironc, outdir, jobs, [k])
    if mode == 'run':
        first, count = int(argv[4]), int(argv[5])
        _, tot = run(ironc, outdir, range(first, first + count), jobs, '--reduce' in argv,
                     handles=handles, closures=closures, globals_=globals_, blocks=blocks,
                     values=values, deep=deep, objects=objects, unfollowed=unfollowed,
                     places=places, parallel=parallel)
        return 1 if (tot.get('MISSED') or tot.get('ELIDE') or tot.get('SPLIT') or
                     tot.get('NARROW')) else 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
