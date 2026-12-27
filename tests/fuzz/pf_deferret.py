"""A local that the function returns and a deferred statement that names
it (manual 4.9; #2743).

A deferred statement runs after `return x` has read its value, so the
caller always receives the value as it was at the `return`. What the
statement finds in the local depends on the value:

  a `var` list      is taken: the statement finds it empty, and what it
                    puts there is released with the frame (a nocopy
                    element it pushed is closed there)
  any other value   is copied for the caller: the statement finds the
                    local as it was and changes its own
  a holder of a     can be neither: the return is E0286
  nocopy part
  a ViewMut of the  written through by the deferred statement: the
  local             return is E0370

A segment is one builder function and its call. The builder declares the
local, may change it before the return, registers the deferred statement
at one of several places (the function block, an inner block that
returns, a loop body that returns, after an early return that is not
taken) and returns the local. The expected lines are what the deferred
statement printed, what a `drop` block printed, and what the caller
reads. Run the area with --valgrind too: a second release of a buffer
prints nothing.

About one program in five is negative: one builder that must not build.
"""
from pf_lang import Expected
from pf_seg import Seg, SegProgram

HELPERS = '''
func name(i: Int) -> String { return "name number {i} long enough for the heap" }

object Row {
    val names: [String]
    val n: Int
}

object Res {
    var id: Int
    init(id: Int) { self.id = id }
    drop { println("res {self.id} dropped") }
}

nocopy object Ticket {
    var id: Int
    init(id: Int) { self.id = id }
    drop { println("ticket {self.id} closed") }
}

object Order {
    val ticket: Ticket
    val note: String
}

func grow(var xs: [String], n: Int) {
    var k = 0
    while k < n {
        xs.push(name(100 + k))
        k += 1
    }
}
'''


def nm(i):
    return f'name number {i} long enough for the heap'


class Kind:
    """One kind of local: its declaration, the ways a deferred statement
    changes it, and what the caller prints."""

    def __init__(self, g):
        self.g = g
        self.r = g.r

    # the value is modelled as a Python object; `seen` is what the
    # deferred statement finds in the local before it changes anything
    def seen(self, v):
        return v

    def bind(self, fn):
        return [f'val got = {fn}(1)']


class Strs(Kind):
    ty = '[String]'
    is_list = True

    def init(self):
        v = [self.r.randint(0, 9) for _ in range(self.r.randint(1, 3))]
        return v, '[' + ', '.join(f'name({i})' for i in v) + ']'

    def before(self, v):
        i = self.r.randint(10, 19)
        return v + [i], [f'out.push(name({i}))']

    def seen(self, v):
        return []

    def actions(self):
        return ('grow', 'assign', 'clear', 'varparam', 'read', 'push_read')

    def deferred(self, act, seen):
        if act == 'grow':
            n = self.r.randint(1, 40)
            return ['var k = 0', f'while k < {n} {{', f'    out.push(name(k))', '    k += 1', '}',
                    'println("deferred {out.len()}")'], [f'deferred {len(seen) + n}']
        if act == 'assign':
            return ['out = [name(7), name(8)]', 'println("deferred {out.len()} {out[0]}")'], \
                   [f'deferred 2 {nm(7)}']
        if act == 'clear':
            return ['out.clear()', 'println("deferred {out.len()}")'], ['deferred 0']
        if act == 'varparam':
            n = self.r.randint(1, 40)
            return [f'grow(out, {n})', 'println("deferred {out.len()}")'], [f'deferred {len(seen) + n}']
        if act == 'push_read':
            return ['out.push(name(5))', 'println("deferred {out.len()} {out[0]}")'], \
                   [f'deferred {len(seen) + 1} {nm(seen[0] if seen else 5)}']
        return ['println("deferred {out.len()}")'], [f'deferred {len(seen)}']

    def caller(self, v):
        return ['println("got {got.len()} {got[0]} {got[got.len() - 1]}")'], \
               [f'got {len(v)} {nm(v[0])} {nm(v[-1])}']


class Ints(Strs):
    ty = '[Int]'

    def init(self):
        v = [self.r.randint(0, 9) for _ in range(self.r.randint(1, 3))]
        return v, '[' + ', '.join(str(i) for i in v) + ']'

    def before(self, v):
        i = self.r.randint(10, 19)
        return v + [i], [f'out.push({i})']

    def actions(self):
        return ('grow', 'assign', 'clear', 'read')

    def deferred(self, act, seen):
        if act == 'grow':
            n = self.r.randint(1, 400)
            return ['var k = 0', f'while k < {n} {{', '    out.push(k)', '    k += 1', '}',
                    'println("deferred {out.len()}")'], [f'deferred {len(seen) + n}']
        if act == 'assign':
            return ['out = [7, 8]', 'println("deferred {out.len()} {out[0]}")'], ['deferred 2 7']
        return super().deferred(act, seen)

    def caller(self, v):
        return ['println("got {got.len()} {got[0]} {got[got.len() - 1]}")'], \
               [f'got {len(v)} {v[0]} {v[-1]}']


class Tickets(Kind):
    ty = '[Ticket]'
    is_list = True

    def init(self):
        self.ids = [self.g.ticket() for _ in range(self.r.randint(1, 2))]
        return list(self.ids), None

    def decl(self):
        return ['var out: [Ticket] = []'] + [f'out.push(Ticket({i}))' for i in self.ids]

    def before(self, v):
        i = self.g.ticket()
        return v + [i], [f'out.push(Ticket({i}))']

    def seen(self, v):
        return []

    def actions(self):
        return ('push', 'read')

    def deferred(self, act, seen):
        if act == 'push':
            i = self.g.ticket()
            # closed when the frame drops the local, before the caller prints
            return [f'out.push(Ticket({i}))', 'println("deferred {out.len()}")'], \
                   ['deferred 1', f'ticket {i} closed']
        return ['println("deferred {out.len()}")'], ['deferred 0']

    def caller(self, v):
        return ['println("got {got.len()} {got[0].id}")'], \
               [f'got {len(v)} {v[0]}'] + [f'ticket {i} closed' for i in v]


class Str(Kind):
    ty = 'String'
    is_list = False

    def init(self):
        i = self.r.randint(0, 9)
        return nm(i), f'name({i})'

    def before(self, v):
        i = self.r.randint(10, 19)
        return v + nm(i), [f'out += name({i})']

    def actions(self):
        return ('assign', 'append', 'read')

    def deferred(self, act, seen):
        if act == 'assign':
            return ['out = name(5) + name(6)', 'println("deferred {out.len()}")'], \
                   [f'deferred {len(nm(5) + nm(6))}']
        if act == 'append':
            return ['out += name(1)', 'println("deferred {out.len()}")'], \
                   [f'deferred {len(seen) + len(nm(1))}']
        return ['println("deferred {out.len()}")'], [f'deferred {len(seen)}']

    def caller(self, v):
        return ['println("got {got}")'], [f'got {v}']


class RowK(Kind):
    ty = 'Row'
    is_list = False

    def init(self):
        v = [self.r.randint(0, 9) for _ in range(self.r.randint(1, 3))]
        return v, 'Row([' + ', '.join(f'name({i})' for i in v) + f'], {len(v)})'

    def before(self, v):
        i = self.r.randint(10, 19)
        return [i], [f'out = Row([name({i})], 1)']

    def actions(self):
        return ('assign', 'read')

    def deferred(self, act, seen):
        if act == 'assign':
            return ['out = Row([name(5), name(6)], 2)', 'println("deferred {out.names.len()} {out.n}")'], \
                   ['deferred 2 2']
        return ['println("deferred {out.names.len()} {out.names[0]}")'], \
               [f'deferred {len(seen)} {nm(seen[0])}']

    def caller(self, v):
        return ['println("got {got.names.len()} {got.names[0]} {got.n}")'], \
               [f'got {len(v)} {nm(v[0])} {len(v)}']


class TupleK(RowK):
    ty = '([String], Int)'

    def init(self):
        v = [self.r.randint(0, 9) for _ in range(self.r.randint(1, 3))]
        return v, '([' + ', '.join(f'name({i})' for i in v) + f'], {len(v)})'

    def before(self, v):
        i = self.r.randint(10, 19)
        return [i], [f'out = ([name({i})], 1)']

    def actions(self):
        return ('assign',)

    def bind(self, fn):
        # (a tuple binding that holds a list cannot be taken apart: E0328)
        return [f'val (xs, n) = {fn}(1)']

    def deferred(self, act, seen):
        return ['out = ([name(5), name(6)], 2)', 'println("deferred")'], ['deferred']

    def caller(self, v):
        return ['println("got {xs.len()} {xs[0]} {n}")'], \
               [f'got {len(v)} {nm(v[0])} {len(v)}']


class SetK(Kind):
    ty = 'Set[String]'
    is_list = False

    def init(self):
        self.first = sorted(set(self.r.randint(0, 9) for _ in range(self.r.randint(1, 3))))
        return set(self.first), None

    def decl(self):
        return ['var out = Set[String]()'] + [f'out.add(name({i}))' for i in self.first]

    def before(self, v):
        i = self.r.randint(10, 19)
        return v | {i}, [f'out.add(name({i}))']

    def actions(self):
        return ('grow', 'clear', 'read')

    def deferred(self, act, seen):
        if act == 'grow':
            n = self.r.randint(20, 60)
            return ['var k = 0', f'while k < {n} {{', '    out.add(name(k))', '    k += 1', '}',
                    'println("deferred {out.len()}")'], [f'deferred {len(seen | set(range(n)))}']
        if act == 'clear':
            return ['out.clear()', 'println("deferred {out.len()}")'], ['deferred 0']
        return ['println("deferred {out.len()}")'], [f'deferred {len(seen)}']

    def caller(self, v):
        probe = sorted(v)[0]
        return [f'println("got {{got.len()}} {{got.has(name({probe}))}} {{got.has(name(77))}}")'], \
               [f'got {len(v)} true false']


class MapK(SetK):
    ty = 'Map[String, String]'

    def decl(self):
        return ['var out = Map[String, String]()'] + [f'out.put("k{i}", name({i}))' for i in self.first]

    def before(self, v):
        i = self.r.randint(10, 19)
        return v | {i}, [f'out.put("k{i}", name({i}))']

    def deferred(self, act, seen):
        if act == 'grow':
            n = self.r.randint(20, 60)
            return ['var k = 0', f'while k < {n} {{', '    out.put("k{k}", name(k + 1))', '    k += 1', '}',
                    'println("deferred {out.len()}")'], [f'deferred {len(seen | set(range(n)))}']
        return super().deferred(act, seen)

    def caller(self, v):
        probe = sorted(v)[0]
        return [f'println("got {{got.len()}} {{got.has("k{probe}")}} {{got.has("k77")}}")'], \
               [f'got {len(v)} true false']


class Arr(Kind):
    ty = '[String; 2]'
    is_list = False

    def init(self):
        v = [self.r.randint(0, 9), self.r.randint(0, 9)]
        return v, f'[name({v[0]}), name({v[1]})]'

    def before(self, v):
        i = self.r.randint(10, 19)
        return [v[0], i], [f'out[1] = name({i})']

    def actions(self):
        return ('write', 'read')

    def deferred(self, act, seen):
        if act == 'write':
            return ['out[0] = name(7)', 'println("deferred {out[0]}")'], [f'deferred {nm(7)}']
        return ['println("deferred {out[1]}")'], [f'deferred {nm(seen[1])}']

    def caller(self, v):
        return ['println("got {got[0]} {got[1]}")'], [f'got {nm(v[0])} {nm(v[1])}']


class OptStr(Kind):
    ty = 'String?'
    is_list = False

    def init(self):
        i = self.r.randint(0, 9)
        return nm(i), f'name({i})'

    def before(self, v):
        i = self.r.randint(10, 19)
        return nm(i), [f'out = name({i})']

    def actions(self):
        return ('null', 'assign')

    def deferred(self, act, seen):
        if act == 'null':
            return ['out = null', 'println("deferred")'], ['deferred']
        return ['out = name(5)', 'println("deferred")'], ['deferred']

    def caller(self, v):
        return ['if got != null {', '    println("got {got}")', '}'], [f'got {v}']


class ResK(Kind):
    """A copyable object with a drop block: each copy is dropped."""
    ty = 'Res'
    is_list = False

    def init(self):
        i = self.g.ticket()
        return i, f'Res({i})'

    def before(self, v):
        return v, []

    def actions(self):
        return ('assign', 'read')

    def deferred(self, act, seen):
        if act == 'assign':
            i = self.g.ticket()
            # the assignment drops the local's value, the frame the new one
            return [f'out = Res({i})', 'println("deferred {out.id}")'], \
                   [f'res {seen} dropped', f'deferred {i}', f'res {i} dropped']
        return ['println("deferred {out.id}")'], [f'deferred {seen}', f'res {seen} dropped']

    def caller(self, v):
        return ['println("got {got.id}")'], [f'got {v}', f'res {v} dropped']


KINDS = (Strs, Strs, Ints, Tickets, Str, RowK, TupleK, SetK, MapK, Arr, OptStr, ResK)
# where the deferred statement is registered and where the return is
PLACES = ('plain', 'plain', 'branch', 'inner', 'loop', 'after_return', 'other')

NEGATIVE = {
    'holder_assign': ('E0286', '''func bad() -> Order {
    var out = Order(Ticket(1), "first note")
    defer { out = Order(Ticket(2), "second note") }
    return out
}'''),
    'holder_read': ('E0286', '''func bad() -> Order {
    var out = Order(Ticket(1), "first note")
    defer println("built {out.note}")
    return out
}'''),
    'holder_inner': ('E0286', '''func bad() -> Order {
    var out = Order(Ticket(1), "first note")
    if out.note.len() > 3 {
        defer { out = Order(Ticket(2), "second note") }
        return out
    }
    return out
}'''),
    'holder_loop': ('E0286', '''func bad() -> Order {
    for i in [1, 2] {
        var out = Order(Ticket(i), "first note")
        defer { out = Order(Ticket(9), "second note") }
        if i == 2 { return out }
    }
    return Order(Ticket(0), "none")
}'''),
    'tuple': ('E0286', '''func bad() -> (Ticket, Int) {
    var out = (Ticket(1), 1)
    defer { out = (Ticket(2), 2) }
    return out
}'''),
    'optional': ('E0286', '''func bad() -> Order? {
    var out: Order? = Order(Ticket(1), "first note")
    defer { out = null }
    return out
}'''),
    'map': ('E0286', '''func bad() -> Map[String, Ticket] {
    var out = Map[String, Ticket]()
    out.put("a", Ticket(1))
    defer { out.put("b", Ticket(2)) }
    return out
}'''),
    'view_array': ('E0370', '''func bad() -> [String; 2] {
    var out: [String; 2] = [name(1), name(2)]
    val v = out.view_mut()
    defer { v[0] = name(9) }
    return out
}'''),
    'view_list': ('E0370', '''func bad() -> [Int] {
    var out: [Int] = [1, 2]
    val v = out.view_mut()
    defer v.fill(9)
    return out
}'''),
    'view_field': ('E0370', '''object Page {
    var names: [String]
    init(n: Int) { self.names = [name(n), name(n + 1)] }
}

func bad() -> Page {
    var out = Page(1)
    val v = out.names.view_mut()
    defer { v[0] = name(9) }
    return out
}'''),
}


class DeferRetGen(SegProgram):
    HELPERS = HELPERS
    NSEGS = (2, 5)
    check_modes = True

    def __init__(self, rng):
        super().__init__(rng)
        self.next_ticket = 0
        self.negative = None
        self.nfn = 0

    def ticket(self):
        self.next_ticket += 1
        return self.next_ticket

    def program(self):
        if self.r.random() < 0.2:
            self.negative = self.r.choice(sorted(NEGATIVE))
            code, fn = NEGATIVE[self.negative]
            self.segs.append(Seg(['val got = bad()', 'println("built")'], [], top=[fn]))
            return
        super().program()

    def model(self):
        if self.negative:
            exp = Expected([], errors={NEGATIVE[self.negative][0]})
        else:
            exp = super().model()
        exp.check_modes = True
        return exp

    def add_segment(self):
        r = self.r
        k = r.choice(KINDS)(self)
        place = r.choice(PLACES)
        self.nfn += 1
        fn = f'build{self.nfn}'
        v, lit = k.init()
        decl = k.decl() if lit is None else [f'var out: {k.ty} = {lit}']
        if r.random() < 0.5:
            v, pre = k.before(v)
        else:
            pre = []
        act = r.choice(k.actions())
        out = []
        ind = lambda ls: ['    ' + l for l in ls]  # noqa: E731
        if place == 'other':
            # a deferred statement that names another local: `out` moves
            lines = decl + pre + ['var log: [String] = [name(0)]',
                                  'defer {', '    grow(log, 3)', '    println("deferred {log.len()}")', '}',
                                  'return out']
            out.append('deferred 4')
        elif place == 'after_return':
            # registered after a return that is not taken, and after one
            # that is: the first leaves it pending for the last return
            taken = r.random() < 0.5
            d, dout = k.deferred(act, k.seen(v))
            lines = decl + pre + [f'if flag == {1 if taken else 2} {{', '    return out', '}',
                                  'defer {'] + ind(d) + ['}', 'return out']
            if not taken:
                out += dout
        else:
            d, dout = k.deferred(act, k.seen(v))
            block = ['defer {'] + ind(d) + ['}']
            if place == 'plain':
                lines = decl + pre + block + ['return out']
            elif place == 'branch':
                lines = decl + pre + block + ['if flag == 1 {', '    return out', '}', 'return out']
            elif place == 'inner':
                lines = decl + pre + ['if flag == 1 {'] + ind(block + ['return out']) + ['}', 'return out']
            else:
                lines = decl + pre + ['var i = 0', 'while i < 3 {'] + \
                        ind(block + ['if i == 0 {', '    return out', '}', 'i += 1']) + ['}', 'return out']
            out += dout
        top = [f'func {fn}(flag: Int) -> {k.ty} {{'] + ind(lines) + ['}']
        cbody, cout = k.caller(v)
        body = [f'println("{fn}")'] + k.bind(fn) + cbody
        self.segs.append(Seg(body, [fn] + out + cout, top=['\n'.join(top)]))


def generate(rng):
    g = DeferRetGen(rng)
    g.program()
    return g
