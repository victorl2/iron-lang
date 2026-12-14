"""Locks held in a field (manual 6.7, 7.1; #1828): an object, an optional
or an enum payload that holds a `Mutex`, an `RWLock` or a `Channel` has a
single owner, as a value holding any other nocopy part has. A closure or a
spawn may only borrow it; a binding that is itself the lock is shared, each
closure and task holding its own reference.

The programs are those of pf_nocopy with other values: a positive program
borrows the holders (lambdas passed to callees that only call them, spawns
awaited in the same block) and stores closures only over the forms that
share (a direct `Mutex`, `RWLock` or `Channel` binding, a `var` holder, a
`shared` holder). Nothing prints when a lock is destroyed, so the oracle
for "destroyed once" is the memory checker: run the area with --valgrind
or --asan, which see the second destroy of a lock copied with its holder.

A negative program (about one in four) holds one capture of a holder that
is not a borrow and must not build, with E0286.
"""
from pf_seg import iron_lit
from pf_nocopy import HELPERS as NOCOPY_HELPERS, LONG, NocopyGen

HELPERS = NOCOPY_HELPERS + '''
object Counter {
    val n: Mutex[Int]
    val tag: String
}

object Gauge {
    val level: RWLock[Int]
    val tag: String
}

object Pipe {
    val ch: Channel[Int]
    val scale: Int
}

object Desk {
    val c: Counter
    val name: String
}

enum Latch {
    Open,
    Held(Mutex[Int])
}

enum Cell {
    Vacant,
    Taken(Counter)
}
'''

EXPR_KINDS = ('counter', 'gauge', 'desk', 'var', 'rc', 'mutex', 'rwlock')


class LockVal:
    """A declared value that is or holds a lock whose value is `id`."""

    def __init__(self, g, kind):
        self.kind = kind
        self.name = g.fresh('x')
        g.next_id += 1
        self.id = g.next_id
        self.tag = g.r.choice(['t', LONG])

    def fresh(self):
        return f'Counter(Mutex({self.id}), {iron_lit(self.tag)})'

    def decl(self):
        n, i, tag = self.name, self.id, iron_lit(self.tag)
        return {
            'counter': f'val {n} = Counter(Mutex({i}), {tag})',
            'gauge': f'val {n} = Gauge(RWLock({i}), {tag})',
            'pipe': f'val {n} = Pipe(Channel[Int](2), {i})',
            'desk': f'val {n} = Desk(Counter(Mutex({i}), {tag}), {tag})',
            'opt': f'val {n}: Counter? = Counter(Mutex({i}), {tag})',
            'latch': f'val {n} = Latch.Held(Mutex({i}))',
            'cell': f'val {n} = Cell.Taken(Counter(Mutex({i}), {tag}))',
            'var': f'var {n} = Counter(Mutex({i}), {tag})',
            'rc': f'val {n} = shared Counter(Mutex({i}), {tag})',
            'mutex': f'val {n} = Mutex({i})',
            'rwlock': f'val {n} = RWLock({i})',
            'channel': f'val {n} = Channel[Int](2)',
        }[self.kind]

    def value(self):
        return self.id

    def drops(self):
        return []

    def read_expr(self):
        n = self.name
        return {
            'counter': f'{n}.n.lock().get() + {n}.tag.len() * 0',
            'var': f'{n}.n.lock().get()', 'rc': f'{n}.n.lock().get()',
            'gauge': f'{n}.level.read().get() + {n}.tag.len() * 0',
            'desk': f'{n}.c.n.lock().get() + {n}.name.len() * 0',
            'mutex': f'{n}.lock().get()',
            'rwlock': f'{n}.read().get()',
        }[self.kind]

    def body(self, k):
        """Statements returning value() * k."""
        n = self.name
        if self.kind in EXPR_KINDS:
            return [f'return ({self.read_expr()}) * {k}']
        if self.kind == 'pipe':
            return [f'{n}.ch.send({n}.scale)', f'return {n}.ch.recv() * {k}']
        if self.kind == 'channel':
            return [f'{n}.send({self.id})', f'return {n}.recv() * {k}']
        if self.kind == 'opt':
            return [f'if {n} != null {{', f'    return {n}.n.lock().get() * {k}', '}', 'return 0']
        if self.kind == 'latch':
            return [f'match {n} {{', f'    Latch.Held(m) -> return m.lock().get() * {k}',
                    '    Latch.Open -> return 0', '}']
        return [f'match {n} {{', f'    Cell.Taken(c) -> return c.n.lock().get() * {k}',
                '    Cell.Vacant -> return 0', '}']


class LockFieldGen(NocopyGen):
    HELPERS = HELPERS
    IMPORTS = ()
    VAL = LockVal
    # (no `latch` in a positive program: a lock that is itself the payload of
    # an enum is never destroyed, a leak filed apart; it is still drawn for
    # the negative programs, which do not run)
    KINDS = ('counter', 'counter', 'gauge', 'pipe', 'desk', 'opt', 'cell',
             'var', 'rc', 'mutex', 'rwlock', 'channel')
    NEG_KINDS = ('counter', 'counter', 'gauge', 'pipe', 'desk', 'opt', 'latch', 'cell', 'param')
    EXPR_KINDS = EXPR_KINDS
    SHARED_KINDS = ('var', 'rc', 'mutex', 'rwlock', 'channel')
    PARAM_KIND = 'counter'
    PARAM_TYPE = 'Counter'


def generate(rng):
    g = LockFieldGen(rng)
    g.program()
    return g
