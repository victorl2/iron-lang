"""Pointers into the payload of an interface value (manual 6.4, #2105).

A method called on a place of interface type may return a pointer to a
field of `self`. The pointer refers to the payload of the value the place
holds at the call: it is good until the place takes another value or the
storage of the place ends, whichever is first. A read after that stops
with "stale pointer dereference"; before the fix it read the new value as
the old type.

The programs keep such pointers in the slots of a hub that lives for the
whole program and read them later, while the places come, go and are
replaced:

  - places: a local `var`, a global, a field of an object in a local, a
    field of a heap object, an element of a fixed array, a `var` parameter
    (the caller's place), a local a closure writes
  - the pointer is made by a call on the place, or by a function that was
    handed the place as a `var` parameter
  - the place is replaced by a direct assignment, by a function it is
    handed to as `var`, by a closure run through a function value, by a
    function that assigns the global, by the assignment of the object the
    field is in, by reversing the array, or by writing a concrete object
    of an implementor into it; with the same implementor or another, with
    implementors that own memory and ones that do not
  - the storage ends: the block of the local, an iteration of a loop, the
    frame of a call, the `free` of the heap object.

The model keeps, for every place, whether its storage is alive and how
often it was replaced; a pointer remembers both. The first read through a
pointer whose place is gone or was replaced ends the program with the
panic; every other read prints the field of the value the place holds.
"""
from pf_lang import Expected, Bail

NI = 4          # ?*Int slots in the hub
MSG = 'stale pointer dereference'


class Panic(Exception):
    pass


class Place:
    __slots__ = ('alive', 'epoch', 'v')

    def __init__(self, v):
        self.alive, self.epoch, self.v = True, 0, v

    def put(self, v):
        self.epoch += 1
        self.v = v


class Scope:
    def __init__(self, parent):
        self.parent = parent
        self.names = {}
        self.defers = []
        self.on_exit = []

    def lookup(self, name):
        s = self
        while s is not None:
            if name in s.names:
                return s.names[name]
            s = s.parent
        raise Bail(f'unbound {name}')


class Model:
    def __init__(self, gen):
        self.g = gen
        self.out = []
        self.slot = [None] * NI
        self.glob = Place(gen.gval[1])
        self.steps = 0
        self.depth = 0

    def tick(self):
        self.steps += 1
        if self.steps > 100000:
            raise Bail('too many steps')

    def place(self, sc, ref):
        if ref[0] == 'global':
            return self.glob
        obj = sc.lookup(ref[1])
        if ref[0] == 'var':
            return obj
        return obj[ref[2]]

    def run_scope(self, stmts, scope):
        for s in stmts:
            self.tick()
            s.run(self, scope)
        for fn in reversed(scope.defers):
            fn()
        for fn in reversed(scope.on_exit):
            fn()


def mk(k, v):
    return f'mk({k}, {v})'


def concrete(k, v):
    return f'Dot({v})' if k == 0 else f'Crate({v + 1000}, {v})'


def text(ref):
    if ref[0] == 'global':
        return 'gsh'
    if ref[0] == 'var':
        return ref[1]
    if ref[0] == 'field':
        return f'{ref[1]}.{ref[2]}'
    return f'{ref[1]}[{ref[2]}]'


def kill_all(places):
    for p in places:
        p.alive = False


# ---------------------------------------------------------------- statements

class DeclVar:
    def __init__(self, name, k, v):
        self.name, self.k, self.v = name, k, v

    def lines(self, ind):
        return [f'{ind}var {self.name}: Shape = {mk(self.k, self.v)}']

    def run(self, m, sc):
        p = Place(self.v)
        sc.names[self.name] = p
        sc.on_exit.append(lambda: kill_all([p]))


class DeclHolder:
    def __init__(self, name, a, b, heap, defer):
        self.name, self.a, self.b, self.heap, self.defer = name, a, b, heap, defer

    def lines(self, ind):
        args = f'{self.a[0]}, {self.a[1]}, {self.b[0]}, {self.b[1]}'
        if not self.heap:
            return [f'{ind}var {self.name} = Holder({args})']
        out = [f'{ind}var {self.name} = heap Holder({args})']
        if self.defer:
            out.append(f'{ind}defer free {self.name}')
        return out

    def run(self, m, sc):
        obj = {'a': Place(self.a[1]), 'b': Place(self.b[1])}
        sc.names[self.name] = obj
        if not self.heap:
            sc.on_exit.append(lambda: kill_all(obj.values()))
        elif self.defer:
            sc.defers.append(lambda: kill_all(obj.values()))


class FreeHolder:
    def __init__(self, name):
        self.name = name

    def lines(self, ind):
        return [f'{ind}free {self.name}']

    def run(self, m, sc):
        kill_all(sc.lookup(self.name).values())


class DeclArr:
    def __init__(self, name, a, b):
        self.name, self.a, self.b = name, a, b

    def lines(self, ind):
        return [f'{ind}var {self.name}: [Shape; 2] = [{mk(*self.a)}, {mk(*self.b)}]']

    def run(self, m, sc):
        obj = {0: Place(self.a[1]), 1: Place(self.b[1])}
        sc.names[self.name] = obj
        sc.on_exit.append(lambda: kill_all(obj.values()))


class Take:
    """The pointer is made by a call on the place, or by a function that
    is handed the place as a `var` parameter."""

    def __init__(self, slot, ref, callee):
        self.slot, self.ref, self.callee = slot, ref, callee

    def lines(self, ind):
        if self.callee:
            return [f'{ind}take{self.slot}({text(self.ref)}, h)']
        return [f'{ind}h.i{self.slot} = {text(self.ref)}.first()']

    def run(self, m, sc):
        p = m.place(sc, self.ref)
        m.slot[self.slot] = (p, p.epoch)


class Replace:
    """form: 'direct', 'set' (handed to a function as `var`), 'closure'
    (a closure run through a function value), 'setg' (a function that
    assigns the global), 'concrete' (a concrete object written into the
    place)."""

    def __init__(self, ref, k, v, form):
        self.ref, self.k, self.v, self.form = ref, k, v, form

    def lines(self, ind):
        t = text(self.ref)
        if self.form == 'set':
            return [f'{ind}set({t}, {self.k}, {self.v})']
        if self.form == 'setg':
            return [f'{ind}setg({self.k}, {self.v})']
        if self.form == 'closure':
            return [f'{ind}run(func() {{ {t} = {mk(self.k, self.v)} }})']
        if self.form == 'concrete':
            return [f'{ind}{t} = {concrete(self.k, self.v)}']
        return [f'{ind}{t} = {mk(self.k, self.v)}']

    def run(self, m, sc):
        m.place(sc, self.ref).put(self.v)


class ReplaceHolder:
    def __init__(self, name, a, b):
        self.name, self.a, self.b = name, a, b

    def lines(self, ind):
        return [f'{ind}{self.name} = Holder({self.a[0]}, {self.a[1]}, {self.b[0]}, {self.b[1]})']

    def run(self, m, sc):
        obj = sc.lookup(self.name)
        obj['a'].put(self.a[1])
        obj['b'].put(self.b[1])


class Reverse:
    def __init__(self, name):
        self.name = name

    def lines(self, ind):
        return [f'{ind}{self.name}.reverse()']

    def run(self, m, sc):
        obj = sc.lookup(self.name)
        a, b = obj[0].v, obj[1].v
        obj[0].put(b)
        obj[1].put(a)


class Read:
    def __init__(self, slot, tag):
        self.slot, self.tag = slot, tag

    def lines(self, ind):
        return [f'{ind}{{', f'{ind}    val q = h.i{self.slot}', f'{ind}    if q != null {{',
                f'{ind}        println("{self.tag} {{q}}")', f'{ind}    }}', f'{ind}}}']

    def run(self, m, sc):
        s = m.slot[self.slot]
        if s is None:
            return
        p, epoch = s
        if not p.alive or p.epoch != epoch:
            raise Panic()
        m.out.append(f'{self.tag} {p.v}')


class Show:
    """A read through a pointer made and used at once: never stale."""

    def __init__(self, ref, tag):
        self.ref, self.tag = ref, tag

    def lines(self, ind):
        return [f'{ind}println("{self.tag} {{{text(self.ref)}.first()}}")']

    def run(self, m, sc):
        m.out.append(f'{self.tag} {m.place(sc, self.ref).v}')


class Nest:
    def __init__(self, stmts):
        self.stmts = stmts

    def lines(self, ind):
        return [f'{ind}if true {{'] + lines_of(self.stmts, ind + '    ') + [f'{ind}}}']

    def run(self, m, sc):
        m.run_scope(self.stmts, Scope(sc))


class Loop:
    def __init__(self, var, n, stmts):
        self.var, self.n, self.stmts = var, n, stmts

    def lines(self, ind):
        return ([f'{ind}for {self.var} in range({self.n}) {{'] +
                lines_of(self.stmts, ind + '    ') + [f'{ind}}}'])

    def run(self, m, sc):
        for _ in range(self.n):
            m.run_scope(self.stmts, Scope(sc))


class If:
    def __init__(self, c, then, other):
        self.c, self.then, self.other = c, then, other

    def lines(self, ind):
        out = [f'{ind}if d > {self.c} {{'] + lines_of(self.then, ind + '    ')
        if self.other is not None:
            out += [f'{ind}}} else {{'] + lines_of(self.other, ind + '    ')
        return out + [f'{ind}}}']

    def run(self, m, sc):
        if sc.lookup('d') > self.c:
            m.run_scope(self.then, Scope(sc))
        elif self.other is not None:
            m.run_scope(self.other, Scope(sc))


class Call:
    def __init__(self, idx, d):
        self.idx, self.d = idx, d

    def lines(self, ind):
        return [f'{ind}f{self.idx}(h, {self.d})']

    def run(self, m, sc):
        m.g.fnmap[self.idx].call(m, self.d)


class CallVar:
    """work<k>(place, h, d): the body runs with the caller's place as its
    `var` parameter `s`."""

    def __init__(self, idx, ref, d):
        self.idx, self.ref, self.d = idx, ref, d

    def lines(self, ind):
        return [f'{ind}work{self.idx}({text(self.ref)}, h, {self.d})']

    def run(self, m, sc):
        m.g.workmap[self.idx].call(m, self.d, m.place(sc, self.ref))


def lines_of(stmts, ind):
    out = []
    for s in stmts:
        out.extend(s.lines(ind))
    return out


class Fn:
    def __init__(self, idx, var_param):
        self.idx, self.var_param = idx, var_param
        self.body = []

    def lines(self):
        head = (f'func work{self.idx}(var s: Shape, h: shared Hub, d: Int) {{' if self.var_param
                else f'func f{self.idx}(h: shared Hub, d: Int) {{')
        return [head] + lines_of(self.body, '    ') + ['}']

    def call(self, m, d, place=None):
        if m.depth > 32:
            raise Bail('deep')
        m.depth += 1
        sc = Scope(None)
        sc.names['d'] = d
        if place is not None:
            sc.names['s'] = place
        try:
            m.run_scope(self.body, sc)
        finally:
            m.depth -= 1


DECLS = '''interface Shape {
    func first() -> *Int
}

object Dot impl Shape {
    val x: Int
    func first() -> *Int { return self.x }
}

object Crate impl Shape {
    val a: Int
    val b: Int
    func first() -> *Int { return self.b }
}

object Bag impl Shape {
    val pad: Int
    val items: [Int]
    val n: Int
    func first() -> *Int { return self.n }
}

func mk(k: Int, v: Int) -> Shape {
    if k == 0 {
        return Dot(v)
    }
    if k == 1 {
        return Crate(v + 1000, v)
    }
    return Bag(7, [v, v + 1], v)
}

object Holder {
    var a: Shape
    var b: Shape
    init(ka: Int, va: Int, kb: Int, vb: Int) {
        self.a = mk(ka, va)
        self.b = mk(kb, vb)
    }
}

object Hub {
%SLOTS%
    init() {
%INIT%
    }
}

func set(var s: Shape, k: Int, v: Int) {
    s = mk(k, v)
}

func setg(k: Int, v: Int) {
    gsh = mk(k, v)
}

func run(f: func() -> Void) {
    f()
}
'''


class IfacePtrGen:
    def __init__(self, rng):
        self.r = rng
        self.n = 0
        self.funcs = []
        self.fnmap = {}
        self.workmap = {}
        self.main = []
        self.gval = self.val()
        self.d0 = rng.randint(0, 3)

    def fresh(self, p):
        self.n += 1
        return f'{p}{self.n}'

    def val(self):
        return (self.r.randrange(3), self.r.randint(1, 999))

    def block(self, ctx, depth, budget):
        """ctx: 'refs' (the places in sight), 'vars' (plain local vars),
        'holders' (stack holders), 'arrs', 'callees', 'works'."""
        r = self.r
        out = []
        refs = list(ctx['refs'])
        holders = list(ctx['holders'])
        arrs = list(ctx['arrs'])
        closable = list(ctx['closable'])
        pending_free = []
        sub = lambda: {**ctx, 'refs': refs, 'holders': holders, 'arrs': arrs, 'closable': closable}
        for _ in range(r.randint(3, budget)):
            x = r.random()
            everywhere = refs + [('global',)]
            if x < 0.10:
                nm = self.fresh('s')
                out.append(DeclVar(nm, *self.val()))
                refs.append(('var', nm))
                closable.append(('var', nm))
            elif x < 0.15:
                nm = self.fresh('ho')
                out.append(DeclHolder(nm, self.val(), self.val(), False, False))
                refs += [('field', nm, 'a'), ('field', nm, 'b')]
                closable += [('field', nm, 'a'), ('field', nm, 'b')]
                holders.append(nm)
            elif x < 0.19:
                nm = self.fresh('hp')
                dfr = r.random() < 0.6
                out.append(DeclHolder(nm, self.val(), self.val(), True, dfr))
                refs += [('field', nm, 'a'), ('field', nm, 'b')]
                if not dfr:
                    pending_free.append(nm)
            elif x < 0.23:
                nm = self.fresh('ar')
                out.append(DeclArr(nm, self.val(), self.val()))
                refs += [('elem', nm, 0), ('elem', nm, 1)]
                arrs.append(nm)
            elif x < 0.43:
                out.append(Take(r.randrange(NI), r.choice(everywhere), r.random() < 0.3))
            elif x < 0.63:
                out.append(Read(r.randrange(NI), self.fresh('rd')))
            elif x < 0.68:
                out.append(Show(r.choice(everywhere), self.fresh('sh')))
            elif x < 0.80:
                ref = r.choice(everywhere)
                forms = ['direct', 'direct', 'set']
                if ref[0] == 'global':
                    forms += ['setg', 'closure']
                if ref in closable:
                    forms.append('closure')
                k, v = self.val()
                if k < 2:
                    forms.append('concrete')
                out.append(Replace(ref, k, v, r.choice(forms)))
            elif x < 0.83 and holders:
                out.append(ReplaceHolder(r.choice(holders), self.val(), self.val()))
            elif x < 0.86 and arrs:
                out.append(Reverse(r.choice(arrs)))
            elif x < 0.90 and depth < 3:
                out.append(Nest(self.block(sub(), depth + 1, max(3, budget - 2))))
            elif x < 0.93 and depth < 3:
                out.append(Loop(self.fresh('i'), r.randint(1, 3),
                                self.block(sub(), depth + 1, max(3, budget - 3))))
            elif x < 0.95 and depth < 3:
                t = self.block(sub(), depth + 1, max(3, budget - 3))
                o = self.block(sub(), depth + 1, max(3, budget - 3)) if r.random() < 0.5 else None
                out.append(If(r.randint(-1, 2), t, o))
            elif x < 0.98 and ctx['callees']:
                out.append(Call(r.choice(ctx['callees']), r.randint(0, 3)))
            elif ctx['works']:
                out.append(CallVar(r.choice(ctx['works']), r.choice(everywhere), r.randint(0, 3)))
        for nm in pending_free:
            out.append(FreeHolder(nm))
        return out

    def generate(self):
        r = self.r
        nf = r.randint(1, 3)
        nw = r.randint(1, 2)
        for k in range(nw, 0, -1):
            fn = Fn(k, True)
            ctx = {'refs': [('var', 's')], 'holders': [], 'arrs': [], 'closable': [],
                   'callees': [], 'works': list(range(k + 1, nw + 1))}
            fn.body = self.block(ctx, 1, 6)
            self.workmap[k] = fn
            self.funcs.insert(0, fn)
        for k in range(nf, 0, -1):
            fn = Fn(k, False)
            ctx = {'refs': [], 'holders': [], 'arrs': [], 'closable': [],
                   'callees': list(range(k + 1, nf + 1)), 'works': list(range(1, nw + 1))}
            fn.body = self.block(ctx, 1, 7)
            self.fnmap[k] = fn
            self.funcs.append(fn)
        ctx = {'refs': [], 'holders': [], 'arrs': [], 'closable': [],
               'callees': list(range(1, nf + 1)), 'works': list(range(1, nw + 1))}
        self.main = self.block(ctx, 0, 14)
        return self

    def render(self):
        slots = [f'    var i{k}: ?*Int' for k in range(NI)]
        init = [f'        self.i{k} = null' for k in range(NI)]
        head = DECLS.replace('%SLOTS%', '\n'.join(slots)).replace('%INIT%', '\n'.join(init))
        lines = head.rstrip('\n').split('\n') + ['', f'var gsh: Shape = {mk(*self.gval)}', '']
        for k in range(NI):
            lines += [f'func take{k}(var s: Shape, h: shared Hub) {{', f'    h.i{k} = s.first()', '}', '']
        for fn in self.funcs:
            lines += fn.lines() + ['']
        lines += ['func main() {', '    val h = shared Hub()', f'    val d = {self.d0}']
        lines += lines_of(self.main, '    ') + ['}']
        return '\n'.join(lines) + '\n'

    def model(self):
        m = Model(self)
        sc = Scope(None)
        sc.names['d'] = self.d0
        try:
            m.run_scope(self.main, sc)
        except Panic:
            e = Expected(m.out, panic=MSG)
            e.leaks_ok = True
            return e
        return Expected(m.out)


def generate(rng):
    g = IfacePtrGen(rng).generate()
    g.lines_cache = g.model()
    return g
