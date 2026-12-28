"""Values that keep a lock or a nocopy object in a container they own
(manual 3.7, 6.7, 6.8; #2400): an object with a list of lock holders, a
list of nocopy objects, a map of either, a bare map of nocopy objects, an
interface value whose implementor keeps such a map and list, an enum
payload and an optional of such an object. A copy of such a value, made
element by element, is not a copy of what its elements hold, so a closure
or a spawn may only borrow it, as it borrows a value that holds a nocopy
part by value.

The programs are those of pf_nocopy with other values: a positive program
borrows the keepers (lambdas passed to callees that only call them, spawns
awaited in the same block, also through a `var` handle that is only
awaited, the turns of a parallel for, which read it in place) and stores closures only over the forms that share (a `var`
keeper, a `shared` one). Every nocopy element prints its id when dropped,
so each must be dropped exactly once; nothing prints when a lock is
destroyed, so the area also runs under valgrind.

A negative program (about one in four) holds one capture of a keeper that
is not a borrow and must not build: E0328 when the keeper holds a list,
E0286 otherwise. Besides the forms of pf_nocopy there are three of this
area: a spawn that returns the keeper it captured (#2592), a spawn whose
handle name is bound again in a nested block that awaits the second task
(#2593), and a `var` handle given another task before its await.
"""
from pf_seg import Seg, iron_lit, ind
from pf_lang import Expected
from pf_nocopy import COMMON_HELPERS, LONG, NocopyGen, inline_call

HELPERS = COMMON_HELPERS + '''
object Counter {
    val n: Mutex[Int]
    val tag: String
}

object Book {
    val cs: [Counter]
    val name: String
}

object Shelf {
    val rs: [Res]
    val name: String
}

object Ledger {
    val by_id: Map[Int, Counter]
    val n: Int
}

object Vault {
    val by_id: Map[Int, Res]
    val n: Int
}

interface Store {
    readonly func size() -> Int
}

object MemStore impl Store {
    val by_id: Map[Int, Res]
    val cs: [Counter]
    readonly func size() -> Int { return self.by_id.len() + self.cs.len() }
}

object NoStore impl Store {
    val n: Int
    readonly func size() -> Int { return self.n }
}

enum Seat {
    Free,
    Taken(Book)
}

func counters(i: Int, tag: String) -> Map[Int, Counter] {
    var m: Map[Int, Counter] = Map()
    m.put(i, Counter(Mutex(i), tag))
    return m
}

func vault(i: Int) -> Map[Int, Res] {
    var m: Map[Int, Res] = Map()
    m.put(i, Res(i))
    return m
}

func store(i: Int, tag: String) -> Store {
    if i < 0 {
        return NoStore(i)
    }
    return MemStore(vault(i), [Counter(Mutex(i), tag)])
}
'''

EXPR_KINDS = ('book', 'shelf', 'ledger', 'vault', 'resmap', 'store', 'var', 'varmap', 'rc')
# the kinds that hold a list (the capture that is not a borrow is E0328)
LIST_KINDS = ('book', 'shelf', 'store', 'opt')


class KeeperVal:
    """A declared value that keeps a lock or a nocopy object whose value is
    `id` in a list or a map."""

    def __init__(self, g, kind):
        self.kind = kind
        self.name = g.fresh('x')
        g.next_id += 1
        self.id = g.next_id
        self.tag = g.r.choice(['t', LONG])

    def book(self):
        return f'Book([Counter(Mutex({self.id}), {iron_lit(self.tag)}), Counter(Mutex(1), "u")], {iron_lit(self.tag)})'

    def shelf(self):
        return f'Shelf([Res({self.id})], {iron_lit(self.tag)})'

    def fresh(self):
        return self.book()

    def decl(self):
        n, i, tag = self.name, self.id, iron_lit(self.tag)
        return {
            'book': f'val {n} = {self.book()}',
            'shelf': f'val {n} = {self.shelf()}',
            'ledger': f'val {n} = Ledger(counters({i}, {tag}), {i})',
            'vault': f'val {n} = Vault(vault({i}), {i})',
            'resmap': f'val {n} = vault({i})',
            'store': f'val {n} = store({i}, {tag})',
            'seat': f'val {n} = Seat.Taken({self.book()})',
            'opt': f'val {n}: Shelf? = {self.shelf()}',
            'var': f'var {n} = {self.shelf()}',
            'varmap': f'var {n} = Vault(vault({i}), {i})',
            'rc': f'val {n} = shared {self.shelf()}',
        }[self.kind]

    def value(self):
        return self.id

    def drops(self):
        return [] if self.kind in ('book', 'ledger', 'seat') else [f'drop {self.id}']

    def read_expr(self):
        n, i = self.name, self.id
        return {
            'book': f'{n}.cs[0].n.lock().get() + {n}.name.len() * 0',
            'shelf': f'{n}.rs[0].id + {n}.name.len() * 0',
            'var': f'{n}.rs[0].id', 'rc': f'{n}.rs[0].id',
            'ledger': f'{n}.n * {n}.by_id.len()',
            'vault': f'{n}.n * {n}.by_id.len()',
            'varmap': f'{n}.n * {n}.by_id.len()',
            'resmap': f'{n}.len() * {i}',
            'store': f'{n}.size() + {i - 2}',
        }[self.kind]

    def body(self, k):
        """Statements returning value() * k."""
        n = self.name
        if self.kind in EXPR_KINDS:
            return [f'return ({self.read_expr()}) * {k}']
        if self.kind == 'opt':
            return [f'if {n} != null {{', f'    return {n}.rs[0].id * {k}', '}', 'return 0']
        return [f'match {n} {{', f'    Seat.Taken(b) -> return b.cs[0].n.lock().get() * {k}',
                '    Seat.Free -> return 0', '}']


class KeeperGen(NocopyGen):
    HELPERS = HELPERS
    IMPORTS = ()
    VAL = KeeperVal
    KINDS = ('book', 'book', 'shelf', 'ledger', 'vault', 'resmap', 'store', 'seat', 'opt',
             'var', 'varmap', 'rc')
    NEG_KINDS = ('book', 'book', 'shelf', 'ledger', 'vault', 'resmap', 'store', 'seat', 'opt',
                 'param')
    EXPR_KINDS = EXPR_KINDS
    # (a `var` keeper that holds a list is the list rule's, E0328, in a
    # stored closure; one that holds a map is shared through its cell)
    SHARED_KINDS = ('varmap', 'rc')
    PARAM_KIND = 'book'
    PARAM_TYPE = 'Book'
    # A parallel for does not copy a keeper: its turns read it in place
    # and the loop ends before the block does, so it is a positive form.
    NEG_FORMS = tuple(f for f in NocopyGen.NEG_FORMS if f != 'parallel')

    def model(self):
        if self.negative:
            kind, form = self.bad
            # (a keeper the task returns is copied by the return, not by the
            # capture: E0286 whatever it holds)
            in_list = form != 'return_captured' and (kind in LIST_KINDS or kind == 'param')
            return Expected([], errors={'E0328' if in_list else 'E0286'})
        return super().model()

    def use(self, v):
        r = self.r
        if r.random() < 0.15:
            # a `var` handle that is only awaited names the same task
            k = r.randint(1, 9)
            h, t = self.fresh('h'), self.fresh('t')
            lines = inline_call(f'var {h} = spawn("w") ', ['{'] + ind(v.body(k)) + ['}'], '')
            return lines + [f'val {t} = await {h}', f'println("{{{t}}}")'], [str(v.value() * k)]
        if v.kind in self.EXPR_KINDS and r.random() < 0.1:
            k = r.randint(1, 9)
            i = self.fresh('i')
            return ([f'for {i} in range(1) parallel {{',
                     f'    println("{{{i} + ({v.read_expr()}) * {k}}}")', '}'], [str(v.value() * k)])
        return super().use(v)

    def seg_negative(self):
        r = self.r
        if r.random() >= 0.3:
            return super().seg_negative()
        kind = r.choice([k for k in self.NEG_KINDS if k != 'param'])
        v = self.VAL(self, kind)
        form = r.choice(['return_captured', 'shadow_await', 'var_reassigned'])
        self.bad = (kind, form)
        k = r.randint(1, 9)
        h, t = self.fresh('h'), self.fresh('t')
        if form == 'return_captured':
            body = [v.decl(), f'val {h} = spawn("w") {{ return {v.name} }}',
                    f'val {t} = await {h}', 'println("done")']
            return Seg(body, [])
        first = inline_call(f'{"var" if form == "var_reassigned" else "val"} {h} = spawn("w") ',
                            ['{'] + ind(v.body(k)) + ['}'], '')
        if form == 'shadow_await':
            body = [v.decl()] + first + ['{'] + ind([f'val {h} = spawn("v") {{ return 1 }}',
                                                     f'val {t} = await {h}',
                                                     f'println("{{{t}}}")']) + ['}']
            return Seg(body, [])
        u = self.fresh('u')
        body = [v.decl()] + first + [f'val {u} = spawn("v") {{ return 1 }}', f'{h} = {u}.take()',
                                     f'val {t} = await {h}', f'println("{{{t}}}")']
        return Seg(body, [])


def generate(rng):
    g = KeeperGen(rng)
    g.program()
    return g
