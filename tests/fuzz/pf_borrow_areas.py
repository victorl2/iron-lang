"""The areas of the borrow generator beyond the first templates (#1111).

pf_borrow.py's families (life, iter, consume, pinned) carry a pointer to a
`Cell` through a handful of fixed holders. The areas here build programs out
of the rest of the language, each a function of the generator `g` (a
pf_borrow.BorrowGen) that returns the body of `scenario()`:

  lang     a pointer to storage of one kind carried into a holder built from
           the type system: a generic object (`Holder[T]`, a `Bag[T]` of
           `[*T]`), a `Map[Int, *Cell]`, an enum payload (`Ref`, the generic
           `Opt[*Cell]`), a tuple, a nested object (a value field of object
           type, written directly, through a `patch` method or a `var`
           parameter), an interface value or a list of them, a closure
           returned by a function or kept by an object; the pointer goes
           through generic functions, tuples and deeper call chains, the
           store through `var` parameter helpers, recursion and mutual
           recursion. Storage: a block, a loop turn, heap, arena, `shared`,
           a list element or a narrowed nullable `var` lent to one call, a
           callee's frame, a captured `var` whose cell a closure keeps or
           not. Near misses keep the storage alive (a restore to a later
           save point, a second `shared` handle, a kept closure) or put a
           live pointer back before the read.

The oracle is pf_borrow.classify. Two things are added to what a run can
tell (see `settle`):
  - a program the generator built so that a rule is broken on every run
    where no run-time check looks (a pointer to a local stored in a global or
    a `shared` object and never read, a data race) sets `g.must`; when every
    function is then `verified` the outcome is `missed`, which fails;
  - a known gap that rejects correct code (`KNOWN_REJECTS`) turns a
    `false_reject` into `known_gap`, by name, as the gaps of KNOWN_GAPS do
    for disagreements.

Areas of the issue that are not generated, and why, are listed in
NOT_GENERATED at the end.
"""
from pf_borrow import Body

# ------------------------------------------------------------------ declarations

DECLS = {
    'Holder': '''object Holder[T] {
    var p: ?*T
    init() {
        self.p = null
    }
    func set(q: *T) {
        self.p = q
    }
}''',
    'hset': 'func hset[T](var h: Holder[T], q: *T) {\n    h.p = q\n}',
    'Bag': '''object Bag[T] {
    var ps: [*T]
    init() {
        self.ps = []
    }
    func add(p: *T) {
        self.ps.push(p)
    }
    readonly func sum(f: func(*T) -> Int) -> Int {
        var n = 0
        for p in self.ps {
            n += f(p)
        }
        return n
    }
}''',
    'Ref': 'enum Ref {\n    Some(*Cell),\n    None,\n}',
    'Opt': 'enum Opt[T] {\n    Some(T),\n    None,\n}',
    'gcell': 'val gcell = Cell(0)',
    'Inner': '''object Inner {
    var p: ?*Cell
    init() {
        self.p = null
    }
}''',
    'Outer': '''object Outer {
    var inn: Inner
    var n: Int
    init() {
        self.inn = Inner()
        self.n = 0
    }
    static func make() -> Outer {
        return Outer()
    }
}''',
    'patchInner': '''patch object Inner {
    func put(q: *Cell) {
        self.p = q
    }
    readonly func peek() -> Int {
        val q = self.p
        if q != null {
            return q.v
        }
        return -1
    }
}''',
    'iset': 'func iset(var i: Inner, q: *Cell) {\n    i.p = q\n}',
    'Src': '''interface Src {
    readonly func get() -> Int
}

object PSrc impl Src {
    val p: *Cell
    readonly func get() -> Int {
        return self.p.v
    }
}

object KSrc impl Src {
    val k: Int
    readonly func get() -> Int {
        return self.k
    }
}''',
    'zero': 'func zero() -> Int {\n    return 0\n}',
    'mkf': 'func mkf(p: *Cell) -> func() -> Int {\n    return func() -> Int {\n        return p.v\n    }\n}',
    'Keeper': '''object Keeper {
    var cb: func() -> Int
    init() {
        self.cb = zero
    }
    func install(f: func() -> Int) {
        self.cb = f
    }
    readonly func run() -> Int {
        return self.cb()
    }
}''',
    'idg': 'func idg[T](p: *T) -> *T {\n    return p\n}',
    'swap2': 'func swap2(a: *Cell, b: *Cell) -> (*Cell, *Cell) {\n    return (b, a)\n}',
    'via_tuple': 'func via_tuple(a: *Cell) -> *Cell {\n    val (x, y) = swap2(a, gcell)\n    return y\n}',
    'via_rec': 'func via_rec(a: *Cell, n: Int) -> *Cell {\n    if n <= 0 {\n        return a\n    }\n'
               '    return via_rec(a, n - 1)\n}',
    'via_opt': 'func via_opt(a: *Cell) -> *Cell {\n    val o: Opt[*Cell] = Opt.Some(a)\n    match o {\n'
               '        Opt.Some(p) -> return p\n        Opt.None -> return gcell\n    }\n    return gcell\n}',
}

# what each declaration needs first
DECL_DEPS = {'hset': ('Holder',), 'patchInner': ('Inner',), 'Outer': ('Inner',),
             'iset': ('Inner',), 'Keeper': ('zero',), 'via_tuple': ('swap2', 'gcell'),
             'via_opt': ('Opt', 'gcell')}


def decl(g, *names):
    for n in names:
        for d in DECL_DEPS.get(n, ()):
            decl(g, d)
        text = DECLS[n]
        if text not in g.tops:
            g.tops.append(text)


def top(g, text):
    if text not in g.tops:
        g.tops.append(text)


def ind(text, n=1):
    return text.replace('\n', '\n' + '    ' * n)


# ------------------------------------------------------------------ holders
#
# A holder is a place that can keep a `*Cell`. Each has a type, an initial
# value, direct stores (`{H}` the holder, `{P}` the place), the body of a
# helper that stores through a `var` parameter `h` (`q` the pointer), the
# body of a reader of a value parameter `h`, and whether a store replaces
# what the holder kept (a live pointer stored after a stale one hides it).

HOLDERS = {
    'gen': dict(decls=('Holder', 'hset'), type='Holder[Cell]', init='Holder[Cell]()',
                stores=('{H}.set({P})', '{H}.p = {P}', 'hset({H}, {P})'),
                keep='h.set(q)', replaces=True,
                read='val q = h.p\nif q != null {\n    return q.v\n}\nreturn -1'),
    'bag': dict(decls=('Bag',), type='Bag[Cell]', init='Bag[Cell]()',
                stores=('{H}.add({P})',), keep='h.add(q)', replaces=False,
                read='return h.sum(func(p: *Cell) -> Int {\n    return p.v\n})',
                read2='var n = 0\nfor p in h.ps {\n    n += p.v\n}\nreturn n'),
    'map': dict(decls=(), type='Map[Int, *Cell]', init='Map[Int, *Cell]()',
                stores=('{H}.put(1, {P})',), keep='h.put(1, q)', replaces=True,
                read='var n = 0\nfor (k, p) in h {\n    n += p.v\n}\nreturn n',
                read2='if h.has(1) {\n    return h.get(1).v\n}\nreturn -1'),
    'enum': dict(decls=('Ref',), type='Ref', init='Ref.None',
                 stores=('{H} = Ref.Some({P})',), keep='h = Ref.Some(q)', replaces=True,
                 read='match h {\n    Ref.Some(p) -> return p.v\n    Ref.None -> return -1\n}\nreturn 0'),
    'opt': dict(decls=('Opt',), type='Opt[*Cell]', init='Opt.None',
                stores=('{H} = Opt.Some({P})',), keep='h = Opt.Some(q)', replaces=True,
                read='match h {\n    Opt.Some(p) -> {\n        val n = p.v\n        return n\n    }\n'
                     '    Opt.None -> return -1\n}\nreturn 0'),
    'tuple': dict(decls=('gcell',), type='(*Cell, Int)', init='(gcell, 0)',
                  stores=('{H} = ({P}, 1)',), keep='h = (q, 1)', replaces=True,
                  read='val (p, n) = h\nreturn p.v + n'),
    'nested': dict(decls=('Outer', 'patchInner', 'iset'), type='Outer', init='Outer.make()',
                   stores=('{H}.inn.p = {P}', '{H}.inn.put({P})', 'iset({H}.inn, {P})'),
                   keep='h.inn.put(q)', replaces=True,
                   read='return h.inn.peek()',
                   read2='val q = h.inn.p\nif q != null {\n    return q.v\n}\nreturn -1'),
    'iface': dict(decls=('Src',), type='Src', init='KSrc(0)',
                  stores=('{H} = PSrc({P})',), keep='h = PSrc(q)', replaces=True,
                  read='return h.get()'),
    'ilist': dict(decls=('Src',), type='[Src]', init='[]',
                  stores=('{H}.push(PSrc({P}))',), keep='h.push(PSrc(q))', replaces=False,
                  read='var n = 0\nfor s in h {\n    n += s.get()\n}\nreturn n'),
    'clo': dict(decls=('zero', 'mkf'), type='func() -> Int', init='zero',
                stores=('{H} = mkf({P})',), keep='h = mkf(q)', replaces=True,
                read='return h()'),
    'keeper': dict(decls=('Keeper', 'mkf'), type='Keeper', init='Keeper()',
                   stores=('{H}.install(mkf({P}))', '{H}.cb = mkf({P})'),
                   keep='h.install(mkf(q))', replaces=True,
                   read='return h.run()'),
}


class Holder:
    def __init__(self, g, kind, name='h'):
        self.g = g
        self.kind = kind
        self.spec = HOLDERS[kind]
        self.name = name
        decl(g, *self.spec['decls'])

    @property
    def type(self):
        return self.spec['type']

    def decl(self, b):
        b.line(f'var {self.name}: {self.type} = {self.spec["init"]}')

    def keeper_fn(self, depth=0):
        """A helper that stores `q` in its `var` parameter: directly, through
        a chain of `depth` more helpers, or through (mutual) recursion."""
        g, k = self.g, self.kind
        base = f'keep_{k}'
        top(g, f'func {base}(var h: {self.type}, q: *Cell) {{\n    {ind(self.spec["keep"])}\n}}')
        if depth == 0:
            return base
        shape = g.pick('chain', 'chain', 'rec', 'mutual')
        g.tag(f'keep_{shape}')
        if shape == 'chain':
            prev = base
            for i in range(1, depth + 1):
                name = f'{base}_{i}'
                top(g, f'func {name}(var h: {self.type}, q: *Cell) {{\n    {prev}(h, q)\n}}')
                prev = name
            return prev
        if shape == 'rec':
            name = f'{base}_rec'
            top(g, f'func {name}(var h: {self.type}, q: *Cell, n: Int) {{\n    if n <= 0 {{\n'
                   f'        {base}(h, q)\n        return\n    }}\n    {name}(h, q, n - 1)\n}}')
            return f'{name}@{depth}'
        a, c = f'{base}_ma', f'{base}_mb'
        top(g, f'func {a}(var h: {self.type}, q: *Cell, n: Int) {{\n    if n <= 0 {{\n'
               f'        {base}(h, q)\n        return\n    }}\n    {c}(h, q, n - 1)\n}}')
        top(g, f'func {c}(var h: {self.type}, q: *Cell, n: Int) {{\n    {a}(h, q, n - 1)\n}}')
        return f'{a}@{depth}'

    def call_store(self, place, depth=0):
        fn = self.keeper_fn(depth)
        if '@' in fn:
            fn, d = fn.split('@')
            return f'{fn}({self.name}, {place}, {d})'
        return f'{fn}({self.name}, {place})'

    def store(self, b, place, call_only=False):
        """Carry a pointer to `place` into the holder. A list element or a
        narrowed `var` may only be a call argument."""
        g = self.g
        depth = g.pick(0, 0, 0, 1, 2, 3)
        if call_only or g.chance(0.35):
            b.line(self.call_store(place, depth))
            return 'call'
        st = g.pick(*self.spec['stores'])
        b.line(st.format(H=self.name, P=self.through(place)))
        # a method or a function stores; an assignment replaces
        return 'direct' if st.startswith('{H} =') or st.startswith('{H}.p =') or \
            st.startswith('{H}.inn.p =') or st.startswith('{H}.cb =') else 'call'

    def through(self, place):
        """The place, or a pointer to it handed through functions."""
        g = self.g
        r = g.rng.random()
        if r < 0.55:
            return place
        how = g.pick('idg', 'via_tuple', 'via_rec', 'via_opt')
        decl(g, how)
        g.tag(how)
        if how == 'via_rec':
            return f'via_rec({place}, {g.pick(0, 1, 3)})'
        return f'{how}({place})'

    def reader(self):
        g, k = self.g, self.kind
        body = self.spec['read']
        name = f'read_{k}'
        if 'read2' in self.spec and g.chance(0.5):
            body = self.spec['read2']
            name = f'read2_{k}'
        top(g, f'func {name}(h: {self.type}) -> Int {{\n    {ind(body)}\n}}')
        if g.chance(0.25):
            # a deeper chain of readers
            top(g, f'func {name}_c(h: {self.type}) -> Int {{\n    return {name}(h) + 0\n}}')
            name += '_c'
        return name

    def expr(self):
        return f'{self.reader()}({self.name})'


def use(g, b, e, how=None, task_ok=True):
    """A statement that reads expression e: here, under a condition, in a
    task or in a deferred print."""
    how = how or g.pick('here', 'here', 'cond', 'task', 'defer')
    if how == 'task' and not task_ok:
        how = 'here'
    g.tag('use_' + how)
    if how == 'cond':
        b.open(f'if cond({g.k()})')
        b.line(f'println("{{{e}}}")')
        b.close()
    elif how == 'task':
        b.line(f'val t = spawn("u") {{\n    return {e}\n}}')
        b.line('println("{await t}")')
    elif how == 'defer':
        b.line(f'defer println("{{{e}}}")')
    else:
        b.line(f'println("{{{e}}}")')


# ------------------------------------------------------------------ storage

def area_lang(g):
    """A pointer to storage of one kind carried into a holder built from the
    type system, and read before or after the storage ended."""
    g.family = 'lang'
    storage = g.pick('block', 'block', 'loop', 'heap', 'arena', 'arena', 'shared', 'shared',
                     'elem', 'narrow', 'frame', 'cell')
    kind = g.pick(*HOLDERS)
    # (a closure holding a pointer may not reach a task: E0379)
    h = Holder(g, kind)
    b = Body()
    g.tag(storage, kind)
    late = g.chance(0.6)
    ended = True        # the storage really ends before the late read
    repaired = False    # a live pointer replaced the stale one before the read
    n = g.rng.randrange(1, 99)
    task_ok = kind not in ('clo', 'keeper', 'iface', 'ilist')
    h.decl(b)
    if storage == 'block':
        b.open(g.pick('', f'if cond({g.k()})', 'if true').strip())
        b.line(f'val c = Cell({n})')
        h.store(b, 'c')
        if not late or g.chance(0.3):
            use(g, b, h.expr(), 'here')
        b.close()
    elif storage == 'loop':
        b.open(f'for i in range({g.pick(1, 2, 3)})')
        if late:
            use(g, b, h.expr(), g.pick('here', 'cond'))
        b.line('val c = Cell(i + 1)')
        h.store(b, 'c')
        if not late:
            use(g, b, h.expr(), 'here')
        b.close()
    elif storage == 'heap':
        b.line(f'val c = heap Cell({n})')
        h.store(b, 'c')
        if not late:
            use(g, b, h.expr(), 'here')
        if g.chance(0.2):
            # a near miss: another heap value is freed
            b.line('val d = heap Cell(2)')
            g.guarded(b, 'free d', closure=False)
            ended = False
            g.tag('near_free')
            if late:
                use(g, b, h.expr(), g.pick('here', 'cond'))
            b.line('free c')
            late = False
        else:
            g.guarded(b, 'free c', closure=False)
    elif storage == 'arena':
        b.line('val a = Arena(4096)')
        end = g.pick('reset', 'restore', 'restore', 'wipe', 'closure')
        g.tag(end)
        if end == 'restore':
            near = g.chance(0.4)
            if near:
                # the save point is taken after the value: restore keeps it
                b.line(f'val c = heap(in: a) Cell({n})')
                b.line('val m = a.save()')
                b.line('val d = heap(in: a) Cell(1)')
                ended = False
                g.tag('near_restore')
            else:
                b.line('val m = a.save()')
                b.line(f'val c = heap(in: a) Cell({n})')
            h.store(b, 'c')
            if not late:
                use(g, b, h.expr(), 'here')
            g.guarded(b, 'a.restore(m)')
        else:
            b.line(f'val c = heap(in: a) Cell({n})')
            h.store(b, 'c')
            if not late:
                use(g, b, h.expr(), 'here')
            if end == 'reset':
                g.guarded(b, 'a.reset()')
            elif end == 'wipe':
                g.guarded(b, f'{g.need("wipe")}(a)')
            else:
                b.line('val r = func() {\n    a.reset()\n}')
                g.guarded(b, g.pick('r()', f'{g.need("apply")}(r)'))
    elif storage == 'shared':
        how = g.pick('assign', 'scope', 'second', 'second_both', 'listed')
        g.tag('sh_' + how)
        if how == 'scope':
            b.open('')
            b.line(f'val s = shared Pair(Cell({n}))')
            h.store(b, 's.c')
            if not late:
                use(g, b, h.expr(), 'here')
            b.close()
        else:
            b.line(f'var s = shared Pair(Cell({n}))')
            if how == 'second':
                # a second local handle keeps the object: a near miss
                b.line('val s2 = s')
                ended = False
            elif how == 'second_both':
                b.line('var s2 = s')
            elif how == 'listed':
                # a handle kept in a list keeps the object: a near miss
                b.line('var hs: [shared Pair] = []')
                b.line('hs.push(s)')
                ended = False
            h.store(b, 's.c')
            if not late:
                use(g, b, h.expr(), 'here')
            b.line('s = shared Pair(Cell(0))')
            if how == 'second_both':
                b.line('s2 = shared Pair(Cell(0))')
            if how == 'second':
                b.line('println("{s2.c.v}")')
    elif storage == 'elem':
        b.line(f'var xs: [Cell] = [Cell({n}), Cell(2)]')
        h.store(b, f'xs[{g.pick(0, 1)}]', call_only=True)
        late = True
    elif storage == 'narrow':
        b.line(f'var oc: Cell? = Cell({n})')
        b.open('if oc != null')
        h.store(b, 'oc', call_only=True)
        b.close()
        end = g.pick('null', 'other', 'none')
        g.tag('narrow_' + end)
        if end == 'null':
            b.line('oc = null')
        elif end == 'other':
            b.line('oc = Cell(7)')
        else:
            ended = False
        late = True
    elif storage == 'frame':
        fb = Body()
        fb.line(f'val c = Cell({n})')
        h.name = 'x'
        h.store(fb, 'c')
        h.name = 'h'
        top(g, f'func mk(var x: {h.type}) {{\n' + '\n'.join(fb.lines) + '\n}')
        b.line('mk(h)')
        late = g.chance(0.6)
    elif storage == 'cell':
        # a pointer to a captured `var`: its cell lives while a closure that
        # shares it is kept
        keep = g.chance(0.5)
        b.line('var f: func() -> Int = zero')
        decl(g, 'zero')
        b.open('')
        b.line(f'var c = Cell({n})')
        b.line('val g = func() -> Int {\n    return c.v\n}')
        if keep:
            b.line('f = g')
            ended = False
            g.tag('cell_kept')
        h.store(b, 'c')
        if not late:
            use(g, b, h.expr(), 'here')
        b.close()
        b.line('println("{f()}")')
    if late and storage not in ('elem', 'narrow', 'frame') and ended and g.chance(0.15) \
            and h.spec['replaces'] and storage != 'loop':
        # a near miss: a live pointer replaces the stale one first
        decl(g, 'gcell')
        repaired = True
        g.tag('repair_' + h.store(b, 'gcell'))
    if late:
        use(g, b, h.expr(), task_ok=task_ok)
    if storage in ('frame',):
        unsafe = True
    elif storage in ('elem', 'narrow'):
        unsafe = ended and not repaired
    elif storage == 'loop':
        unsafe = True
    else:
        unsafe = late and ended and not repaired
    g.safe = not unsafe
    return b


# ------------------------------------------------------------------ the oracle's additions

# A known gap that rejects a correct program: a `false_reject` of a program
# with one of these tags is counted as `known_gap` under that name.
#   store_adds   a store by a call (a `var` parameter helper, `Map.put`, a
#                generic setter) is added to what the destination held, so a
#                live pointer stored after a stale one does not hide it
#                (BORROW-CHECK.md, "B1, the other way")
KNOWN_REJECTS = {'repair_call': 'store_adds', 'turns': 'store_adds'}


# A disagreement (or a `missed` rule) from a shape listed under "Not
# followed" in BORROW-CHECK.md: counted as `known_gap` under the name.
#   rc_aggregate  a pointer into a `shared` object kept in a row that stands
#                 for several pointers: a list, a map, an object whose field
#                 is a list, an interface value (B1, `forget_aggregate_rc`)
#   narrow_setter a call-scoped pointer into a narrowed variable stored by a
#                 call, read after the variable is given another value (B1)
#   rc_list_field a `shared` list in a field changed while it is iterated: the
#                 field may be given another list (B3, `start_for`)
#   iface_effects a list changed by the implementation of an interface method
#                 called while the list is held: B3 reads the effects of a
#                 body, and a call through an interface has none (B3)
#   method_writes a task that writes a `shared` object only inside a method
#                 it calls: what a method writes is a "may" fact, so B7
#                 counts the call as a read (B7, "a second holder")
#   consume_var_param  a resource consumed through a `var` parameter
#                 (`finish(var i: Image)` calling `i.unload()`, B2)
#   view_callee   a view of a global list changed by a function the code
#                 calls by name (the always-on view check follows direct
#                 changes, `var` arguments and lambdas only)
def area_gap(tags):
    t = set(tags)
    if {'iter2', 'iface'} <= t:
        return 'iface_effects'
    if {'sharedw', 'method'} <= t and t & {'race_call', 'race_read'}:
        return 'method_writes'
    if {'image', 'unload_helper'} <= t:
        return 'consume_var_param'
    if t & {'shared'} and t & {'bag', 'map', 'ilist', 'iface'}:
        return 'rc_aggregate'
    if {'narrow', 'narrow_other'} <= t:
        return 'narrow_setter'
    if {'iter2', 'shared', 'field'} <= t:
        return 'rc_list_field'
    if {'views', 'global'} <= t and t & {'named', 'chain'}:
        return 'view_callee'
    return None


def known_reject(tags):
    return next((KNOWN_REJECTS[t] for t in tags if t in KNOWN_REJECTS), None)


AREAS = {'lang': area_lang}
# against the 11 of pf_borrow's own families (life 5, iter 3, consume 2,
# pinned 1)
WEIGHTS = {'lang': 6}
OLD = {'life': 5, 'iter': 3, 'consume': 2, 'pinned': 1}


def choose(g):
    """The area of this program: a function of g, or None for one of
    pf_borrow's own families. PF_BORROW_AREAS=a,b restricts the choice."""
    import os
    only = [a for a in os.environ.get('PF_BORROW_AREAS', '').split(',') if a]
    names = [a for a in list(OLD) + list(AREAS) if not only or a in only]
    w = [OLD.get(a) or WEIGHTS[a] for a in names]
    a = g.rng.choices(names, w)[0]
    if a in OLD:
        g.family = a
        return lambda g_: getattr(g_, a)()
    return AREAS[a]


def classify(g, ironc, d, name, build=None):
    """pf_borrow.classify on g's program, then settle(). A program that
    imports a library (raylib) is built by `ironc build`, which links it:
    the cached runtime does not."""
    import pf_borrow
    src = g.render()
    imports = getattr(g, 'imports', None)
    if imports:
        src = ''.join(f'import {m}\n' for m in imports) + '\n' + src
    if getattr(g, 'own_build', False):
        build = None
    return settle(g, pf_borrow.classify(ironc, d, name, src, safe=g.safe, build=build))


def settle(g, res):
    """The outcome after the generator's own knowledge: a definite violation
    no run-time check sees, and the listed gaps that reject correct code."""
    st = res['status']
    if st == 'clean' and getattr(g, 'must', False):
        res['status'] = 'missed'
        res['detail'] = 'every function is verified and the program breaks a rule ' \
                        f'no run-time check sees ({",".join(g.tags)})'
    tags = [g.family] + g.tags
    if res['status'] in ('disagree', 'missed'):
        k = area_gap(tags)
        if k:
            res['status'] = 'known_gap'
            res['gap'] = k
    if res['status'] == 'false_reject':
        # a function the analysis did not finish is unverified with no
        # reason: "unfinished means unverified" (manual 6.9.2)
        k = known_reject(tags) or ('unfinished' if res.get('code') is None else None)
        if k:
            res['status'] = 'known_gap'
            res['gap'] = k
    return res


# Areas of #1111 that are not generated, with the reason.
NOT_GENERATED = {
    'library boundary': 'a library built with `ironc build` and a consumer of its stub '
                        'under `--borrow-check=strict`: two builds and a link per program, '
                        'and a consumer of a checked stub fails to link today (duplicate '
                        'constructors, "Linking a checked stub consumer" in BORROW-CHECK.md); '
                        'tests/integration/borrow_stub.sh covers the shapes by hand',
    'weak handles, nocopy lending': 'generated by pf_borrow.py (life: `takeh`, `weak`; '
                                    'iter: `nocopy`), not again here',
}
