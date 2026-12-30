"""Borrow checker against the run-time pointer checks (manual 6.9,
docs/dev/BORROW-CHECK.md): programs biased toward what the checker reasons
about, whose run either passes every pointer check or stops at one.

Each program is one scenario function called from `main`, plus the helpers
it needs. The families:

  life     a checked pointer to storage of one kind (a block local, a frame
           local, heap, arena with reset / restore / an arena of a block,
           a field of a `shared` object, a list element lent to a call)
           carried into a holder (an optional local, a `Hub` through a
           method, a `var` parameter or two levels of them, a `PtrBox`, a
           closure, a list of pointers, a global `Hub`), the storage ended
           or not (directly, under a condition the checker cannot decide,
           through a closure, by `defer`), and the holder read (here, in a
           callee, in a deferred call, in a task, after the scenario
           returned)
  iter     a list (local, global, a field) iterated by a `for` loop or by a
           callee that runs a callback, or one of its elements lent to a
           call (`*T`, `var` and `nocopy` parameters, a view), and changed
           meanwhile through a closure, a named function, a `var` parameter
           or a method (clear, pop, remove, growth, reassignment)
  consume  heap values freed and used, freed twice, freed by a closure or
           `defer`; task handles awaited twice (in a list, by index, by
           a helper that is given the list);
           `Box` used inside `//iron:noborrow` functions
  pinned   a method running on an arena receiver while a callback resets
           the arena; an interface variable replaced while one of its
           methods runs

There is no model of the output: the oracle (prog_fuzz.py, check_borrow)
compares the stamps of `ironc check --report-borrow=json` with the run.
A run that stops at a pointer check while every function of the program
is stamped `verified` is a disagreement. The stamps and summaries of the
`life`, `iter` and `consume` programs are also compared with the reference
model of the rules (borrow_model.py). The source uses neither `&` nor
`*var`: places are passed to `*T` parameters directly and changed through
`var` parameters.
"""
import json
import os
import random
import re
import subprocess

from pf_lang import Expected

PRELUDE = '''object Cell {
    val v: Int
}

object Hub {
    var p: ?*Cell
    init() {
        self.p = null
    }
    func set(q: *Cell) {
        self.p = q
    }
    func get() -> Int {
        val q = self.p
        if q != null {
            return q.v
        }
        return -1
    }
}

object PtrBox {
    val p: *Cell
}

object Pair {
    val c: Cell
}

func cond(n: Int) -> Bool {
    return n % 3 == 1
}
'''

# helpers by name; a scenario asks for the ones it uses
HELPERS = {
    'ptr': 'func ptr(p: *Cell) -> *Cell {\n    return p\n}',
    'ptr2': 'func ptr2(p: *Cell) -> *Cell {\n    return ptr(p)\n}',
    'read': 'func read(p: *Cell) -> Int {\n    return p.v\n}',
    'readq': 'func readq(q: ?*Cell) -> Int {\n    if q != null {\n        return q.v\n    }\n'
             '    return -1\n}',
    'readh': 'func readh(h: Hub) -> Int {\n    val q = h.p\n    if q != null {\n        return q.v\n    }\n'
             '    return -1\n}',
    'readb': 'func readb(b: PtrBox) -> Int {\n    return b.p.v\n}',
    'readl': 'func readl(ps: [*Cell]) -> Int {\n    var n = 0\n    for p in ps {\n'
             '        n += p.v\n    }\n    return n\n}',
    'keep': 'func keep(var h: Hub, q: *Cell) {\n    h.p = q\n}',
    'keepm': 'func keepm(var h: Hub, q: *Cell) {\n    h.set(q)\n}',
    'keep2': 'func keep2(var h: Hub, q: *Cell) {\n    keep(h, q)\n}',
    'keepo': 'func keepo(var h: Hub, q: ?*Cell) {\n    h.p = q\n}',
    'addp': 'func addp(var ps: [*Cell], q: *Cell) {\n    ps.push(q)\n}',
    'setp': 'func setp(var ps: [*Cell], q: *Cell) {\n    ps.set(0, q)\n}',
    'setup': 'func setup(var ps: [*Cell], q: *Cell) {\n    ps.set_unchecked(0, q)\n}',
    'callf': 'func callf(f: func() -> Int) -> Int {\n    return f()\n}',
    'apply': 'func apply(f: func() -> Void) {\n    f()\n}',
    'apply2': 'func apply2(f: func() -> Void) {\n    apply(f)\n}',
    'maybe': 'func maybe(n: Int, f: func() -> Void) {\n    if cond(n) {\n        f()\n    }\n}',
    'wipe': 'func wipe(a: Arena) {\n    a.reset()\n}',
    'each': 'func each(xs: [Cell], f: func(Int) -> Void) {\n    for x in xs {\n        f(x.v)\n    }\n}',
    'each2': 'func each2(xs: [Cell], f: func(Int) -> Void) {\n    each(xs, f)\n}',
    'eachi': 'func eachi(xs: [Cell], f: func(Int) -> Void) {\n    var i = 0\n'
             '    while i < xs.len() {\n        f(xs[i].v)\n        i += 1\n    }\n}',
    'hold': 'func hold(p: *Cell, f: func() -> Void) -> Int {\n    f()\n    return p.v\n}',
    'holdv': 'func holdv(var c: Cell, f: func() -> Void) -> Int {\n    f()\n    return c.v\n}',
    'holdr': 'func holdr(c: Cell, f: func() -> Void) -> Int {\n    f()\n    return c.v\n}',
    'grow': 'func grow(var xs: [Cell]) {\n    for i in range(64) {\n        xs.push(Cell(i))\n    }\n}',
    'shrink': 'func shrink(var xs: [Cell]) {\n    xs.clear()\n}',
    'takeh': 'func takeh(var s: shared Pair) {\n    s = shared Pair(Cell(0))\n}',
}

HELPER_DEPS = {'ptr2': ('ptr',), 'keep2': ('keep',), 'apply2': ('apply',),
               'each2': ('each',), 'maybe': ()}

PANICS = ('dangling stack pointer to frame', 'stale pointer dereference',
          'arena restored to a stale save point', 'list changed while',
          'interface value was replaced while', 'interface parameter rebound',
          'while one of its methods is running', 'double free detected',
          'unwrap() on null Box', 'task has already been moved or awaited',
          # a map loop reaching an entry removed during it (no generated
          # program reads a key it did not put)
          'key not found in map',
          # the element lent by value, handed to a new owner (#2310)
          'of an element that is in use',
          # a method that writes inside a list, a map or a set of an
          # interface value that a call reads by value (#2384)
          'a value that is in use was changed',
          # an object with a `drop` block in the element a round of a `for`
          # loop reads, released under the round (#2382)
          'an element that a for loop is reading was released',
          # a builder in the element a round reads, whose buffer would
          # move or be given away under the round (#2539)
          'StringBuilder changed while a for loop is reading')


class Body:
    def __init__(self, depth=1):
        self.lines = []
        self.depth = depth

    def line(self, s):
        for part in s.split('\n'):
            self.lines.append('    ' * self.depth + part)

    def open(self, s):
        self.line(s + ' {')
        self.depth += 1

    def close(self, tail=''):
        self.depth -= 1
        self.line('}' + tail)


class BorrowGen:
    def __init__(self, rng):
        self.rng = rng
        self.helpers = []
        self.tops = []       # extra top-level declarations (globals, objects, functions)
        self.after = []      # statements of main after the scenario returned
        self.family = None
        self.tags = []      # the choices that shaped the program, to group findings
        # no path of the program breaks a rule: a rejection of it is a false one
        self.safe = False
        self.storage = None
        self.any_output = True
        self.leaks_ok = True

    # -- helpers
    def need(self, *names):
        for n in names:
            for d in HELPER_DEPS.get(n, ()):
                self.need(d)
            if n not in self.helpers:
                self.helpers.append(n)
        return names[0] if names else None

    def k(self):
        """An argument of cond() the checker cannot see through: either
        outcome at run time."""
        return self.rng.randrange(6)

    def pick(self, *opts):
        return self.rng.choice(opts)

    def tag(self, *t):
        self.tags.extend(str(x) for x in t)

    def chance(self, p):
        return self.rng.random() < p

    def guarded(self, b, stmt, closure=True):
        """stmt, maybe under a condition decided at run time (in a closure
        `maybe` runs, unless the statement may not be in one: `free`)"""
        r = self.rng.random()
        if not closure and 0.32 <= r < 0.38:
            r = 0.5
        if r < 0.25:
            b.open(f'if cond({self.k()})')
            b.line(stmt)
            b.close()
            return 'cond'
        elif r < 0.32:
            b.open(f'for i in range({self.pick(1, 2)})')
            b.line(stmt)
            b.close()
            return 'cond'
        elif r < 0.38:
            b.line(f'maybe({self.k()}, func() {{\n    {stmt}\n}})'.replace('\n    ', '\n    '))
            self.need('maybe')
            return 'closure'
        else:
            b.line(stmt)
        return None

    def tag_release(self, form):
        """the only `shared` handle assigned: the shapes B1 does not follow"""
        if form == 'closure':
            self.tag('rc_closure')
        elif form == 'cond':
            self.tag('rc_cond')

    # -- life: a pointer outlives (or not) what it points to
    def holder(self):
        kinds = ['q', 'hub_m', 'hub_f', 'box', 'clo', 'list', 'ghub']
        return self.pick(*kinds)

    def holder_decl(self, b, h):
        if h == 'q':
            b.line('var q: ?*Cell = null')
        elif h in ('hub_m', 'hub_f'):
            b.line('var h = Hub()')
        elif h == 'box':
            b.line('val g0 = Cell(0)')
            b.line(f'var bx = PtrBox({self.need("ptr")}(g0))')
        elif h == 'clo':
            b.line('var f: func() -> Int = func() -> Int {\n    return 0\n}')
        elif h == 'list':
            b.line('var ps: [*Cell] = []')
        elif h == 'ghub':
            if 'var gh = Hub()' not in self.tops:
                self.tops.append('var gh = Hub()')

    def store(self, b, h, place, elem=False):
        """Statements that carry a pointer to `place` into holder h. An
        element is only ever written directly as a call argument."""
        if h == 'q':
            fn = self.need(self.pick('ptr', 'ptr2'))
            b.line(f'q = {fn}({place})')
        elif h == 'hub_m':
            b.line(f'h.set({place})')
        elif h == 'hub_f':
            fn = self.need(self.pick('keep', 'keepm', 'keep2', 'keepo'))
            b.line(f'{fn}(h, {place})')
        elif h == 'box':
            b.line(f'bx = PtrBox({self.need("ptr")}({place}))')
        elif h == 'clo':
            b.line(f'val p = {self.need("ptr")}({place})')
            if self.chance(0.5):
                b.line('f = func() -> Int {\n    return p.v\n}')
            else:
                b.line('f = func() -> Int {\n    return p.v + 1\n}')
        elif h == 'list':
            # `set` and `set_unchecked` keep what they are given as `push`
            # does (#2782). Drawn from a copy of the stream, so the other
            # draws of a seed are the ones they were before. The slot holds
            # a pointer to a global first, which nothing ends.
            side = random.Random()
            side.setstate(self.rng.getstate())
            how = side.choice(('set', 'set_unchecked')) if side.random() < 0.4 else None
            if how:
                self.tag('list_' + how)
                if 'val gseat = Cell(0)' not in self.tops:
                    self.tops.append('val gseat = Cell(0)')
                b.open('if ps.len() == 0')
                b.line(f'ps.push({self.need("ptr")}(gseat))')
                b.close()
                if self.chance(0.5):
                    fn = self.need('setp' if how == 'set' else 'setup')
                    b.line(f'{fn}(ps, {place})')
                else:
                    b.line(f'ps.{how}(0, {self.need("ptr")}({place}))')
            elif self.chance(0.5):
                b.line(f'{self.need("addp")}(ps, {place})')
            else:
                b.line(f'ps.push({self.need("ptr")}({place}))')
        elif h == 'ghub':
            b.line(f'gh.set({place})')

    def use_expr(self, h):
        if h == 'q':
            return self.pick('q.v', f'{self.need("readq")}(q)')
        if h in ('hub_m', 'hub_f'):
            return self.pick('h.get()', f'{self.need("readh")}(h)')
        if h == 'box':
            return self.pick('bx.p.v', f'{self.need("readb")}(bx)')
        if h == 'clo':
            return self.pick('f()', f'{self.need("callf")}(f)')
        if h == 'list':
            # an element read at its index (#1110); a loop turn reads the
            # list before its first element is appended
            if self.storage != 'loop' and self.chance(0.4):
                return 'ps[0].v'
            return self.pick(f'{self.need("readl")}(ps)', 'ps.len()')
        if h == 'ghub':
            return 'gh.get()'

    def use(self, b, h, how=None):
        e = self.use_expr(h)
        how = how or self.pick('here', 'here', 'cond', 'task', 'defer')
        if h == 'q' and e == 'q.v':
            b.open('if q != null')
            b.line('println("{q.v}")')
            b.close()
            return
        if how == 'cond':
            b.open(f'if cond({self.k()})')
            b.line(f'println("{{{e}}}")')
            b.close()
        elif how == 'task' and h not in ('clo', 'ghub'):
            b.line(f'val t = spawn("u") {{\n    return {e}\n}}')
            b.line('println("{await t}")')
        elif how == 'defer':
            b.line(f'defer println("{{{e}}}")')
        else:
            b.line(f'println("{{{e}}}")')

    def life(self):
        self.family = 'life'
        rng = self.rng
        storage = self.pick('block', 'block', 'frame', 'heap', 'heap', 'arena', 'arena',
                            'shared', 'elem', 'loop')
        self.storage = storage
        h = self.holder()
        b = Body()
        self.tag(storage, h)
        self.holder_decl(b, h)
        late = self.chance(0.6)    # read the holder after the storage ended
        if storage == 'block':
            b.open(self.pick('', f'if cond({self.k()})', 'if true').strip() or '')
            b.line(f'val c = Cell({rng.randrange(1, 99)})')
            self.store(b, h, 'c')
            if not late or self.chance(0.3):
                self.use(b, h, 'here')
            b.close()
            if late:
                self.use(b, h)
        elif storage == 'loop':
            # the pointer kept by one iteration is read by the next
            b.open(f'for i in range({self.pick(1, 2, 3)})')
            if late:
                self.use(b, h, self.pick('here', 'cond'))
            b.line('val c = Cell(i + 1)')
            self.store(b, h, 'c')
            if not late:
                self.use(b, h, 'here')
            b.close()
        elif storage == 'frame':
            if h in ('q', 'box', 'clo'):
                h = 'hub_f'
                b = Body()
                self.holder_decl(b, h)
            name = 'mk'
            sig = {'hub_m': 'var h: Hub', 'hub_f': 'var h: Hub', 'list': 'var ps: [*Cell]',
                   'ghub': ''}[h]
            fb = Body()
            fb.line(f'val c = Cell({rng.randrange(1, 99)})')
            self.store(fb, h, 'c')
            if not late:
                self.use(fb, h, 'here')
            self.tops.append(f'func {name}({sig}) {{\n' + '\n'.join(fb.lines) + '\n}')
            arg = {'hub_m': 'h', 'hub_f': 'h', 'list': 'ps', 'ghub': ''}[h]
            if self.chance(0.3) and arg:
                self.tops.append(f'func mk2(var x: {sig.split(": ", 1)[1]}) {{\n    mk(x)\n}}')
                b.line(f'mk2({arg})')
            else:
                b.line(f'mk({arg})')
            if late:
                self.use(b, h)
        elif storage == 'heap':
            scoped = self.chance(0.3)
            if scoped:
                b.open('')
            b.line(f'val c = heap Cell({rng.randrange(1, 99)})')
            how = self.pick('free', 'free', 'defer')
            if how == 'defer':
                b.line('defer free c')
            place = 'c'
            if self.chance(0.5):
                b.line('val c2 = c')
                place = 'c2'
            self.store(b, h, place)
            if not late:
                self.use(b, h, 'here')
            if how == 'free':
                self.guarded(b, 'free c', closure=False)
            if late and not scoped:
                self.use(b, h, self.pick('here', 'cond', 'task'))
            if scoped:
                b.close()
                if late:
                    self.use(b, h)
            elif how == 'defer' and late:
                b = self._reorder_defer(b)
        elif storage == 'arena':
            end = self.pick('reset', 'restore', 'wipe', 'closure', 'block')
            if end == 'block':
                b.open('')
            b.line('val a = Arena(4096)')
            if end == 'restore':
                b.line(f'val keep_me = heap(in: a) Cell({rng.randrange(1, 99)})')
                b.line('val m = a.save()')
            b.line(f'val c = heap(in: a) Cell({rng.randrange(1, 99)})')
            self.store(b, h, 'c')
            if not late:
                self.use(b, h, 'here')
            if end == 'reset':
                self.guarded(b, 'a.reset()')
            elif end == 'restore':
                self.guarded(b, 'a.restore(m)')
            elif end == 'wipe':
                self.guarded(b, f'{self.need("wipe")}(a)')
            elif end == 'closure':
                b.line('val r = func() {\n    a.reset()\n}')
                self.guarded(b, self.pick('r()', f'{self.need("apply")}(r)',
                                          f'{self.need("apply2")}(r)'))
            if end == 'block':
                b.close()
            if late:
                self.use(b, h, self.pick('here', 'cond'))
        elif storage == 'shared':
            b.line(f'var s = shared Pair(Cell({rng.randrange(1, 99)}))')
            if self.chance(0.3):
                b.line('val s2 = s')
            self.store(b, h, 's.c')
            if not late:
                self.use(b, h, 'here')
            end = self.pick('assign', 'takeh', 'weak')
            self.tag(end)
            if end == 'assign':
                self.tag_release(self.guarded(b, 's = shared Pair(Cell(0))'))
            elif end == 'takeh':
                self.tag_release(self.guarded(b, f'{self.need("takeh")}(s)'))
            else:
                b.line('val w = s.weak()')
                self.tag_release(self.guarded(b, 's = shared Pair(Cell(0))'))
                b.line('val back = w.shared()')
                b.open('if back != null')
                b.line('println("{back.c.v}")')
                b.close()
            if late:
                self.use(b, h, self.pick('here', 'cond'))
        elif storage == 'elem':
            b.line(f'var xs: [Cell] = [Cell({rng.randrange(1, 99)}), Cell(2)]')
            if h == 'clo':
                h = 'hub_m'
                b = Body()
                self.holder_decl(b, h)
                b.line(f'var xs: [Cell] = [Cell({rng.randrange(1, 99)}), Cell(2)]')
            if h in ('q', 'box') and self.chance(0.5):
                # through a callee that returns the element pointer
                self.store(b, h, f'xs[{self.pick(0, 1)}]')
            else:
                self.store(b, h, f'xs[{self.pick(0, 1)}]')
            if late:
                self.use(b, h)
        if h == 'ghub' and late and self.chance(0.5):
            self.after.append('println("{gh.get()}")')
        # a pointer to a local in a global breaks B4 whether it is read or not;
        # one left in a caller's variable by `mk` breaks B1 in `mk`; a holder
        # that outlives a loop turn or the call an element was lent to borrows
        # from storage that ended, and any use of it breaks B1
        self.safe = not late and h != 'ghub' and storage not in ('frame', 'loop', 'elem')
        return b

    def _reorder_defer(self, b):
        return b

    # -- iter: a list changed while iterated or while an element is lent
    def iter(self):
        self.family = 'iter'
        b = Body()
        where = self.pick('local', 'local', 'global', 'field')
        init = '[Cell(1), Cell(2), Cell(3)]'
        if where == 'local':
            b.line(f'var xs: [Cell] = {init}')
            L = 'xs'
        elif where == 'global':
            self.tops.append(f'var gxs: [Cell] = {init}')
            L = 'gxs'
        else:
            self.tops.append('object Bag {\n    var xs: [Cell]\n    init() {\n'
                             f'        self.xs = {init}\n    }}\n'
                             '    func wipe() {\n        self.xs.clear()\n    }\n'
                             '    func fill() {\n        for i in range(64) {\n'
                             '            self.xs.push(Cell(i))\n        }\n    }\n'
                             '    func each(f: func(Int) -> Void) {\n        for x in self.xs {\n'
                             '            f(x.v)\n        }\n    }\n}')
            b.line('var o = Bag()')
            L = 'o.xs'
        mut = self.mutation(L, where)
        if self.chance(0.2):
            # a near miss: the closure changes another list
            b.line('var ys: [Cell] = [Cell(5)]')
            mut = self.mutation('ys', 'local')
            self.safe = True
            self.tag('other')
        form = self.pick('for', 'for', 'each', 'each2', 'eachi', 'hold', 'holdv', 'holdr',
                         'nocopy', 'view', 'meach')
        if form == 'meach' and where != 'field':
            form = 'each'
        lam = self.route(mut)
        self.tag(where, form, mut.split('(')[0].split('\n')[0])
        if form == 'for':
            b.open(f'for x in {L}')
            b.open(f'if x.v == {self.pick(1, 2, 3)}')
            inner = self.pick('apply', 'apply2', 'named', 'direct_call')
            if inner in ('named', 'direct_call') and where != 'global':
                inner = 'apply'
            if inner == 'direct_call':
                fn = self.named_mut(mut, L)
                b.line(f'{fn}()')
            elif inner == 'named':
                b.line(f'{self.need("apply")}({self.named_mut(mut, L)})')
            else:
                b.line(f'{self.need(inner)}({lam})')
            b.close()
            b.close()
        elif form == 'meach':
            b.line(f'o.each(func(n: Int) {{\n    if n == {self.pick(1, 2, 3)} {{\n'
                   f'        {self.route_call(lam)}\n    }}\n}})')
        elif form in ('each', 'each2', 'eachi'):
            self.need(form)
            b.line(f'{form}({L}, func(n: Int) {{\n    if n == {self.pick(1, 2, 3)} {{\n'
                   f'        {self.route_call(lam)}\n    }}\n}})')
        elif form in ('hold', 'holdv', 'holdr'):
            self.need(form)
            b.line(f'val r = {form}({L}[{self.pick(0, 1)}], {lam})')
            b.line('println("{r}")')
        elif form == 'nocopy':
            self.tops.append('nocopy object Tok {\n    val n: Int\n}')
            self.tops.append('func usetok(t: Tok, f: func() -> Void) -> Int {\n    f()\n    return t.n\n}')
            b.line('var ts = [Tok(1), Tok(2)]')
            m = self.pick('ts.clear()', 'ts.pop()', 'ts.remove(0)',
                          'for i in range(64) {\n        ts.push(Tok(i))\n    }')
            b.line(f'val r = usetok(ts[{self.pick(0, 1)}], func() {{\n    {m}\n}})')
            b.line('println("{r}")')
        elif form == 'view':
            b.line(f'val vw = {L}.view()')
            b.line(f'{self.need("apply")}({lam})')
            b.line('println("{vw.len()}")')
        b.line(f'println("{{{L}.len()}}")')
        return b

    def mutation(self, L, where):
        opts = [f'{L}.clear()', f'{L}.pop()', f'{L}.remove(0)',
                'grow', 'shrink', 'push64', f'{L} = [Cell(9)]']
        if where == 'field':
            opts += ['o.wipe()', 'o.fill()']
        m = self.pick(*opts)
        if m == 'grow':
            return f'{self.need("grow")}({L})'
        if m == 'shrink':
            return f'{self.need("shrink")}({L})'
        if m == 'push64':
            return f'for i in range(64) {{\n    {L}.push(Cell(i))\n}}'
        return m

    def route(self, mut):
        """A closure that applies mut, maybe under a run-time condition."""
        body = mut.replace('\n', '\n    ')
        if self.chance(0.3):
            body = f'if cond({self.k()}) {{\n        ' + body.replace('\n', '\n    ') + '\n    }'
        return f'func() {{\n    {body}\n}}'

    def route_call(self, lam):
        return f'{self.need("apply")}({lam.replace(chr(10), chr(10) + "        ")})'

    def named_mut(self, mut, L):
        self.tops.append('func mutate() {\n    ' + mut.replace('\n', '\n    ') + '\n}')
        return 'mutate'

    # -- consume: freed, awaited or taken values used again
    def consume(self):
        self.family = 'consume'
        b = Body()
        kind = self.pick('free', 'free', 'double', 'tasks', 'tasks_call', 'task', 'box', 'box')
        self.tag(kind)
        if kind == 'free':
            b.line(f'val c = heap Cell({self.rng.randrange(1, 99)})')
            how = self.pick('direct', 'loop')
            if how == 'direct':
                self.guarded(b, 'free c', closure=False)
            else:
                b.open('for i in range(2)')
                b.open(f'if i == {self.pick(0, 1)}')
                b.line('free c')
                b.close()
                b.close()
            self.use_heap(b, 'c')
        elif kind == 'double':
            b.line(f'val c = heap Cell({self.rng.randrange(1, 99)})')
            if self.chance(0.5):
                b.line('defer free c')
            else:
                self.guarded(b, 'free c', closure=False)
            b.line('println("{c.v}")')
            self.guarded(b, 'free c', closure=False)
        elif kind == 'task':
            b.line('val t = spawn("t") {\n    return 7\n}')
            self.guarded(b, 'println("{await t}")')
            b.line('val v = await t' if self.chance(0.2) else 'println("done")')
            if 'val v' in b.lines[-1]:
                b.line('println("{v}")')
        elif kind == 'tasks':
            b.line('var ts: [Task[Int]] = []')
            b.open('for i in range(3)')
            b.line('val t = spawn("t") {\n    return i\n}')
            b.line('ts.push(t.take())')
            b.close()
            i, j = self.rng.randrange(3), self.rng.randrange(3)
            b.line(f'var i = {i}')
            b.line(f'println("{{await ts[i]}}")')
            how = self.pick('lit', 'local', 'call')
            if how == 'lit':
                b.line(f'println("{{await ts[{j}]}}")')
            elif how == 'local':
                b.line(f'val j = {j}')
                b.line('println("{await ts[j]}")')
            else:
                self.tops.append('func idx(n: Int) -> Int {\n    return n % 3\n}')
                b.line(f'println("{{await ts[idx({j})]}}")')
            b.open(f'for k in range(3)')
            b.open('if k != i')
            b.line('println("{await ts[k]}")')
            b.close()
            b.close()
        elif kind == 'tasks_call':
            # a helper ends the handle of an element of the list it is given
            # (6.9.3): the element is then awaited here, or another one is
            b.line('var ts: [Task[Int]] = []')
            b.open('for i in range(3)')
            b.line('val t = spawn("t") {\n    return i\n}')
            b.line('ts.push(t.take())')
            b.close()
            i, j = self.rng.randrange(3), self.rng.randrange(3)
            how = self.pick('tget', 'tlog', 'tfin', 'twrap', 'tlit', 'teither', 'tflag', 'tpick',
                            'tparam')
            self.tag(how)
            lst = 'ts: [Task[Int]]'
            get = f'func tget({lst}, i: Int) -> Task[Int] {{\n    return ts[i].take()\n}}'
            extra = ''
            if how == 'tparam':
                # ended when the caller's own `val` is true: a branch that
                # tests it decides whether `ts[0]` is still live
                self.tops.append('func tparam(' + lst + ', run: Bool) {\n    if run {\n'
                                 '        println("{await ts[0]}")\n    }\n}')
                b.line(f'val go = cond({self.k()})')
                b.line('tparam(ts, go)')
                b.open(f'if {self.pick("go", "not go")}')
                b.line(f'println("{{await ts[{self.pick(0, 1)}]}}")')
                b.close()
                b.line('println("{await ts[2]}")')
                return b
            if how == 'tpick':
                self.tops.append('func pick(n: Int) -> Int {\n    val k = n % 3\n'
                                 '    if k > 1 { return 0 }\n    return k\n}')
                self.tops.append(get)
                b.line(f'println("{{await tget(ts, pick({i}))}}")')
                b.line(f'println("{{await ts[pick({i})]}}")')
                return b
            if how == 'tflag':
                extra = self.pick(', true', ', false')
                i = 0
                self.tops.append(f'func tflag({lst}, i: Int, first: Bool) -> Task[Int] {{\n'
                                 '    if first { return ts[i].take() }\n'
                                 '    return ts[2].take()\n}')
            elif how == 'tget':
                self.tops.append(get)
            elif how == 'tlog':
                self.tops.append(f'func tlog({lst}, i: Int) -> Task[Int] {{\n    println("take")\n'
                                 '    val t = ts[i].take()\n    println("{ts.len()}")\n'
                                 '    return t.take()\n}')
            elif how == 'tfin':
                self.tops.append(f'func tfin({lst}, i: Int) -> Task[Int] {{\n'
                                 '    val v = await ts[i]\n    println("{v}")\n'
                                 '    val t = spawn("u") {\n        return 5\n    }\n'
                                 '    return t.take()\n}')
            elif how == 'twrap':
                self.tops.append(get)
                self.tops.append(f'func twrap({lst}, i: Int) -> Task[Int] {{\n    println("wrap")\n'
                                 '    return tget(ts, i)\n}')
            elif how == 'tlit':
                i = 1
                self.tops.append(f'func tlit({lst}, i: Int) -> Task[Int] {{\n    println("{{i}}")\n'
                                 '    return ts[1].take()\n}')
            else:
                # ended on one path only: not followed (KNOWN_GAPS)
                self.tag('task_call_cond')
                i = 0
                self.tops.append(f'func teither({lst}, i: Int) -> Task[Int] {{\n'
                                 f'    if cond({self.k()}) {{\n        return ts[i].take()\n    }}\n'
                                 '    return ts[2].take()\n}')
            # the helper with a literal index ends `ts[1]`, as written
            arg = 'lit' if how == 'tlit' else self.pick('lit', 'local')
            if arg == 'local':
                b.line(f'val i = {i}')
            b.line(f'println("{{await {how}(ts, {"i" if arg == "local" else i}{extra})}}")')
            if self.chance(0.5):
                b.line('println("between")')
            # the same element is the same index written the same way
            if arg == 'local':
                b.line('println("{await ts[i]}")' if self.chance(0.5) else
                       f'println("{{await ts[{(i + 1) % 3}]}}")')
            else:
                b.line(f'println("{{await ts[{j}]}}")')
        elif kind == 'box':
            free = self.chance(0.5)
            self.safe = True
            fb = ['val b = Box(Cell(41))']
            if free:
                fb.append('b.free()' if self.chance(0.6) else 'if cond(%d) {\n        b.free()\n    }' % self.k())
            fb.append('val p = b.unwrap()')
            fb.append('return p.v')
            self.tops.append('//iron:noborrow\nfunc boxed() -> Int {\n    ' + '\n    '.join(fb) + '\n}')
            if self.chance(0.5):
                self.tops.append('func killb(var b: Box[Cell]) {\n    b.free()\n}')
                self.tops.append('//iron:noborrow\nfunc boxed2() -> Int {\n    var b = Box(Cell(5))\n'
                                 '    killb(b)\n    return b.unwrap().v\n}')
                b.line('println("{boxed2()}")')
            b.line('println("{boxed()}")')
        return b

    def use_heap(self, b, c):
        how = self.pick('direct', 'callee', 'cond', 'hub')
        if how == 'direct':
            b.line(f'println("{{{c}.v}}")')
        elif how == 'callee':
            b.line(f'println("{{{self.need("read")}({c})}}")')
        elif how == 'cond':
            b.open(f'if cond({self.k()})')
            b.line(f'println("{{{c}.v}}")')
            b.close()
        else:
            b.line('var h = Hub()')
            b.line(f'h.set({c})')
            b.line('println("{h.get()}")')

    # -- pinned: a receiver freed or an interface replaced while a method runs
    def pinned(self):
        self.family = 'pinned'
        b = Body()
        # (a heap receiver cannot be freed by a closure: E0212)
        kind = self.pick('arena', 'arena', 'iface', 'iface_named')
        self.tag(kind)
        if kind in ('heap', 'arena'):
            self.tops.append('object Item {\n    val n: Int\n    func visit(f: func() -> Void) {\n'
                             '        f()\n        println("{self.n}")\n    }\n}')
            if kind == 'heap':
                b.line('var it = heap Item(7)')
                end = 'free it'
            else:
                b.line('val a = Arena(4096)')
                b.line('var it = heap(in: a) Item(7)')
                end = self.pick('a.reset()', f'{self.need("wipe")}(a)')
            body = end
            if self.chance(0.4):
                body = f'if cond({self.k()}) {{\n        {end}\n    }}'
            via = self.pick('method', 'callee')
            lam = f'func() {{\n    {body}\n}}'
            if via == 'method':
                b.line(f'it.visit({lam})')
            else:
                self.tops.append('func visit_it(var x: Item, f: func() -> Void) {\n    x.visit(f)\n}')
                b.line(f'visit_it(it, {lam})')
        else:
            self.tops.append('interface Act {\n    func act(f: func() -> Void)\n}')
            self.tops.append('object Small impl Act {\n    val n: Int\n    func act(f: func() -> Void) {\n'
                             '        f()\n        println("small {self.n}")\n    }\n}')
            self.tops.append('object Other impl Act {\n    val n: Int\n    func act(f: func() -> Void) {\n'
                             '        f()\n        println("other {self.n}")\n    }\n}')
            repl = 'x = Small(1)' if kind == 'iface' else 'gx = Small(1)'
            if kind == 'iface':
                b.line('var x: Act = Other(7)')
                recv = 'x'
            else:
                self.tops.append('var gx: Act = Other(7)')
                self.tops.append('func replace_gx() {\n    gx = Small(2)\n}')
                recv = 'gx'
                repl = self.pick('gx = Small(1)', 'replace_gx()')
                if repl == 'replace_gx()':
                    self.tag('replace_gx')
            if self.chance(0.4):
                repl = f'if cond({self.k()}) {{\n        {repl}\n    }}'
            b.line(f'{recv}.act(func() {{\n    {repl}\n}})')
        return b

    def program(self):
        # the areas of pf_borrow_areas.py, or one of the families above
        import pf_borrow_areas
        area = pf_borrow_areas.choose(self)
        if area is not None:
            self.body = area(self)
            return
        fam = self.rng.choices(('life', 'iter', 'consume', 'pinned'), (5, 3, 2, 1))[0]
        self.body = getattr(self, fam)()

    def render(self):
        parts = [PRELUDE]
        for n in self.helpers:
            parts.append(HELPERS[n] + '\n')
        seen = set()
        for t in self.tops:
            if t in seen:
                continue
            seen.add(t)
            parts.append(t + '\n')
        parts.append('func scenario() {\n' + '\n'.join(self.body.lines) + '\n}\n')
        main = ['    scenario()'] + ['    ' + a for a in self.after] + ['    println("end")']
        parts.append('func main() {\n' + '\n'.join(main) + '\n}\n')
        return '\n'.join(parts)

    def model(self):
        return Expected([])


def generate(rng):
    g = BorrowGen(rng)
    g.program()
    return g


def named_calls(src):
    """The program with every `h.set(p)` and `h.get()` on a `Hub` written
    `Hub.set(h, p)` and `Hub.get(h)`, the same calls (#3635): the stamps, the
    summaries and the run must be what they are for the first form. A name
    is a `Hub` where its declaration says so: `gh` in the whole program, any
    other in its function."""
    out = []
    for part in re.split(r'(?m)^(?=func |object |interface )', src):
        hubs = set(re.findall(r'\b(\w+)(?:: | = )Hub\b', part))
        if re.search(r'(?m)^var gh = Hub\(', src):
            hubs.add('gh')
        out.append(re.sub(r'(?<![\w.])(\w+)\.(set|get)\((\)?)',
                          lambda m: f'Hub.{m[2]}({m[1]}' + (')' if m[3] else ', ')
                          if m[1] in hubs else m[0], part))
    return ''.join(out)


# ------------------------------------------------------------------ oracle

# The rule of each code (manual 6.9): what a rejection is counted under in
# the over-rejection metric (prog_fuzz.py, borrow_rejections).
RULE_OF = {'E0374': 'B5', 'E0375': 'B2', 'E0376': 'B1', 'E0377': 'B3', 'E0378': 'B4',
           'E0379': 'B7', 'E0380': 'B7'}


def rules_of(unverified):
    """The rules the unverified functions break, sorted; a function the
    analysis did not finish counts as `unfinished`."""
    return sorted({RULE_OF.get((u[3] or {}).get('code'), 'unfinished') for u in unverified})


def package_stamps(report):
    """[(line, name, stamp, reason)] of the package's functions, by line."""
    try:
        data = json.loads(report)
    except ValueError:
        return None
    out = []
    for f in data.get('functions', []):
        if f.get('group') == 'package':
            out.append((f['line'], f['name'], f['stamp'], f.get('reason')))
    return sorted(out)


def package_summaries(report):
    """Every field the report gives the package's functions, by line."""
    try:
        data = json.loads(report)
    except ValueError:
        return None
    return sorted(json.dumps(f, sort_keys=True) for f in data.get('functions', [])
                  if f.get('group') == 'package')


def enclosing(stamps, line):
    """The function whose body holds `line`: the last one declared above it
    (a lambda belongs to the function it is written in)."""
    best = None
    for f in stamps:
        if f[0] <= line:
            best = f
    return best


def run_cmd(cmd, timeout=120, cwd=None, env=None):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8',
                           errors='replace', timeout=timeout, cwd=cwd, env=env)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return None, '', 'timeout'


def classify(ironc, d, name, src_text, run=True, safe=False, build=None, model=False):
    """Build and run one program and compare the run with the stamps.
    Returns a dict: status, and what the report needs (see BORROW-CHECK.md,
    "The randomized differential test")."""
    d = os.path.abspath(d)
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, name + '.iron')
    with open(src, 'w', encoding='utf-8') as f:
        f.write(src_text)
    res = {'status': None}
    rc, out, err = run_cmd([ironc, 'check', '--borrow-check=off', '--report-borrow=json', src])
    if rc is None or rc >= 128 or rc < 0:
        res.update(status='ironc_crash', detail=err[-2000:])
        return res
    stamps = package_stamps(out)
    errs = re.findall(r'error\[(E\d{4})\]', err)
    if rc != 0 or stamps is None:
        res.update(status='rejected', code=(errs or ['?'])[0],
                   detail=next((l for l in err.splitlines() if 'error' in l), err[:300]))
        if run and errs and set(errs) == {'E0377'} and 'view' in err:
            # A view of a global, of a part of one or of a local that a
            # closure shares, changed by code that is called: an error of
            # every build (#2840). Built with the rule waived, the run says
            # whether the rejection stands for a failure (`waived`).
            exe = os.path.join(d, name + '.bin')
            b = run_cmd([ironc, 'build', '--no-borrow-check', src, '-o', exe], timeout=300)
            if b[0] != 0:
                res['waived'] = 'cfail'
                return res
            runner = [exe]
            if os.environ.get('PF_BORROW_MEMCHECK'):
                runner = ['valgrind', '--quiet', '--error-exitcode=99', exe]
            r = run_cmd(runner, timeout=int(os.environ.get('PF_TIMEOUT', '60')) * 4, cwd=d)
            text = r[2] or ''
            res['waived'] = ('invalid' if r[0] == 99 or '== Invalid' in text else
                             'clean' if r[0] == 0 else 'stopped')
            res['waived_detail'] = text[:600]
        return res
    res['stamps'] = stamps
    res['functions'] = len(stamps)
    if model:
        # the reference model of the rules against the report (#1130)
        import borrow_model
        res['model'], why = borrow_model.check(src_text, out)
        if why:
            res['model_detail'] = why
    unverified = [f for f in stamps if f[2] == 'unverified']
    res['rules'] = rules_of(unverified)
    res['verified'] = sum(1 for f in stamps if f[2] == 'verified')
    res['all_verified'] = not unverified
    # the same stamps and summaries with the standard library bodies the
    # program cannot reach left out, as `ironc check` analyzes by default
    # (#1288, stdlib_reach.h): the report itself analyzes the library whole
    rce, oute, erre = run_cmd([ironc, 'check', '--borrow-check=off', '--report-borrow=json', src],
                              env=dict(os.environ, IRON_STDLIB_ELIDE_REPORT='1'))
    if rce != rc or erre != err or package_summaries(oute) != package_summaries(out):
        res.update(status='elide', detail=f'whole rc={rc}, elided rc={rce}: ' +
                   (erre if erre != err else oute)[:600])
        return res
    # the switch: with the checker on, exactly the unverified functions fail
    rc2, _, err2 = run_cmd([ironc, 'check', '--borrow-check', src])
    codes2 = set(re.findall(r'error\[(E03[78]\d)\]', err2))
    if rc2 is None or rc2 >= 128 or rc2 < 0:
        res.update(status='ironc_crash', detail=err2[-2000:])
        return res
    if bool(unverified) != (rc2 != 0) or (unverified and not codes2):
        res.update(status='switch', detail=f'unverified={[f[1] for f in unverified]} '
                   f'--borrow-check rc={rc2}: ' + err2[:600])
        return res
    if not run:
        res['status'] = 'checked'
        return res
    exe = os.path.join(d, name + '.bin')
    if build:
        # the program's C linked against a runtime built once (prog_fuzz.py
        # --cached-runtime): most of a build is otherwise the runtime's
        b = build(src, d, exe)
        rc3, out3, err3 = b.returncode, b.stdout, b.stderr
    else:
        rc3, out3, err3 = run_cmd([ironc, 'build', '--borrow-check=off', src, '-o', exe], timeout=300)
    if rc3 != 0:
        res.update(status='cfail', detail=(out3 + err3)[-1500:])
        return res
    limit = int(os.environ.get('PF_TIMEOUT', '60'))
    # PF_BORROW_MEMCHECK: the run is under valgrind, and a memory error or
    # a leak fails the program whatever its stamps say (the areas whose
    # programs are kept alive by generated code, pf_borrow_areas.py)
    memcheck = bool(os.environ.get('PF_BORROW_MEMCHECK'))
    runner = [exe]
    if memcheck:
        runner = ['valgrind', '--quiet', '--error-exitcode=99', '--leak-check=full',
                  '--errors-for-leak-kinds=definite', exe]
        limit *= 4
    rc4, out4, err4 = run_cmd(runner, timeout=limit, cwd=d)
    if rc4 is None:
        # a machine busy with other work can stall a short program once
        rc4, out4, err4 = run_cmd(runner, timeout=limit, cwd=d)
    res['executed'] = True
    if memcheck and (rc4 == 99 or '== Invalid' in (err4 or '')):
        res.update(status='missed', detail='valgrind: ' + (err4 or '')[:1500])
        return res
    if rc4 is None:
        res['status'] = 'timeout'
        return res
    # The borrow audit of the run (the build carries the stamp table,
    # IRON_BORROW_AUDIT): "borrow audit:" when the check fired in code that
    # is verified all the way down from main.
    audit_bug = 'borrow audit:' in err4
    res['audit_bug'] = audit_bug
    m = re.search(r'^  function: (.+) \[(\w+)', err4, re.M)
    if m:
        res['audit_site'] = m.group(1)
    if rc4 == 0:
        res['out'] = out4
        if unverified:
            u = unverified[0]
            res.update(status='false_reject' if safe else 'reject_ran', code=(u[3] or {}).get('code'),
                       detail=f'{u[1]}: {(u[3] or {}).get("message")}')
        else:
            res['status'] = 'clean'
        return res
    msg = next((l for l in err4.splitlines() if l.startswith('iron:') or l.startswith('panic:')), '')
    if msg.startswith('iron: destructor panicked'):
        # a check that fired inside a `drop` block is reported as the cause
        msg = next((l for l in err4.splitlines() if l.startswith('  cause:')), msg)
    kind = next((p for p in PANICS if p in msg), None)
    if kind is None:
        res.update(status='other_exit', detail=f'rc={rc4} {msg or err4[-300:]}')
        return res
    res['panic'] = kind
    site = re.search(r'site: (.+):(\d+)$', err4, re.M)
    fn = None
    if site and os.path.basename(site.group(1)) == name + '.iron':
        fn = enclosing(stamps, int(site.group(2)))
    res['site'] = fn[1] if fn else None
    vouched = [f for f in stamps if f[2] == 'vouched']
    if (fn and fn[2] == 'vouched') or (fn is None and vouched):
        # a vouched function is where it fired, or may be (no site)
        res['status'] = 'vouched'
    elif unverified and audit_bug:
        # main is fully verified, so no unverified function is reachable
        # from it: the run broke a rule in verified code all the same
        res['status'] = 'disagree'
        res['detail'] = (f'{msg} (in {res.get("audit_site") or res["site"] or "?"}; '
                         f'unverified but not reached: {[u[1] for u in unverified]})\n' + err4[:600])
    elif unverified:
        res['status'] = 'site_verified' if fn and fn[2] == 'verified' else 'agree'
        res['detail'] = f'{unverified[0][1]}: {(unverified[0][3] or {}).get("code")}'
    else:
        res['status'] = 'disagree'
        res['detail'] = f'{msg} (in {res["site"] or "?"})\n' + err4[:600]
    # where the oracle and the run's own audit differ (a stdlib function on
    # the way that is not fully verified, a check without a site in vouched
    # code); counted, not failed
    if res['status'] == 'disagree' and not audit_bug:
        res['audit_mismatch'] = 'not reported by the audit'
    return res


# statuses that fail the run; the others are counted
# (`over_reject`: a near miss of pf_borrow_areas.area_operand rejected)
FAILING = ('disagree', 'switch', 'elide', 'cfail', 'ironc_crash', 'timeout', 'missed',
           'over_reject')

# Choices that lead to a disagreement the checker does not follow by design
# (docs/dev/BORROW-CHECK.md, "Not followed"); such a program is counted as
# `known_gap` instead of failing:
#   task_call_cond  a helper that takes a task handle out of the list it is
#               given on one of its paths only (B2: a summary lists what a
#               function ends on every way out)
KNOWN_GAPS = ('task_call_cond',)


def known_gap(tags):
    return next((t for t in tags if t in KNOWN_GAPS), None)
