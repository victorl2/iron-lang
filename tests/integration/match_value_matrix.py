#!/usr/bin/env python3
"""The matrix behind tests/integration/match_value/accept/kept_*.iron (#2964):
kinds of value by the positions that keep the value of a `match` (manual
4.7.1).

The value an arm makes is stored into a hidden binding and read where the
match was written. Where that read is kept (an element, a field, a payload,
a cell, the start of a reduce) the value moves: the program must print what
it prints with the arm's construction written in place of the match, so no
`copy` block runs and each `drop` block runs once.

Usage: match_value_matrix.py fixtures IRONC DIR   rewrites DIR/kept_<kind>.iron, one program
                                                  for each kind with every position, and its
                                                  .expected: the output of the same program
                                                  with the construction in place of each
                                                  match (test_match_value then runs the
                                                  match under valgrind in two builds)
       match_value_matrix.py programs OUT_DIR     for each cell <cell>.m.iron (the match)
                                                  and <cell>.f.iron (the construction in
                                                  its place)
       match_value_matrix.py compare IRONC OUT_DIR
                                                  builds and runs both programs of each
                                                  cell, also for the positions that lend,
                                                  and lists the cells whose outputs
                                                  differ
"""
import os
import subprocess
import sys

PRE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Res {
    var n: Int
    init(i: Int) { self.n = i }
    copy { println("copy res {self.n}") }
    drop { println("drop res {self.n}") }
}
object Pair {
    val r: Res
    val label: String
}
object Named {
    val label: String
    val n: Int
}
enum Slot {
    Full(Res),
    Free,
}
nocopy object Tok {
    val id: Int
    drop { println("drop tok {self.id}") }
}
interface Shape {
    readonly func area() -> Int
}
object Square impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
    drop { println("drop square {self.side}") }
}
object Bag {
    val items: [String]
    val n: Int
}
func counter(n: Int) -> func() -> Int {
    val s = name(n)
    return func() -> Int { return s.len() + n }
}
func slot_n(s: Slot) -> Int {
    match s {
        Slot.Full(r) -> { return r.n }
        Slot.Free -> { return 0 }
    }
}
'''

# kind: (type, construction(i), text of `r`, never copied implicitly)
KINDS = {
    'res':     ('Res', lambda i: f'Res({i})', '{r.n}', False),
    'pair':    ('Pair', lambda i: f'Pair(Res({i}), name({i}))', '{r.r.n} {r.label}', False),
    'tuple':   ('(Res, Int)', lambda i: f'(Res({i}), {i})', 'TUPLE', False),
    'opt':     ('Res?', lambda i: f'opt_res({i})', 'OPT', False),
    'enum':    ('Slot', lambda i: f'Slot.Full(Res({i}))', '{slot_n(r)}', False),
    'farr':    ('[Res; 2]', lambda i: f'two_res({i})', '{r[0].n}', False),
    'string':  ('String', lambda i: f'name({i})', '{r}', False),
    'named':   ('Named', lambda i: f'Named(name({i}), {i})', '{r.label} {r.n}', False),
    'shared':  ('shared Res', lambda i: f'shared Res({i})', '{r.n}', False),
    'closure': ('func() -> Int', lambda i: f'counter({i})', '{r()}', False),
    'int':     ('Int', lambda i: f'{i}', '{r}', False),
    # Never copied implicitly: they move as the others do.
    'list':    ('[Res]', lambda i: f'[Res({i})]', '{r.len()}', True),
    'iface':   ('Shape', lambda i: f'make_shape({i})', '{r.area()}', True),
    'tok':     ('Tok', lambda i: f'Tok({i})', '{r.id}', True),
    'bag':     ('Bag', lambda i: f'Bag([name({i})], {i})', '{r.items[0]} {r.n}', True),
}
HELP = {
    'farr': 'func two_res(i: Int) -> [Res; 2] { return [Res(i), Res(i * 10)] }\n',
    'opt': 'func opt_res(i: Int) -> Res? { return Res(i) }\n',
    'iface': 'func make_shape(n: Int) -> Shape { return Square(n) }\n',
}


def show(kind, expr):
    """Statements that print the value `expr` evaluates to (a place)."""
    text = KINDS[kind][2]
    if KINDS[kind][3]:
        # Naming the element would copy it: these are read where they lie.
        return ['println("got ' + text.replace('{r', '{' + expr) + '")'] if expr != 'u' else []
    if text == 'TUPLE':
        return [f'val (sa, sb) = {expr}', 'println("got {sa.n} {sb}")']
    if text == 'OPT':
        return [f'val so = {expr}', 'if so != null { println("got {so.n}") }']
    if expr != 'r':
        return [f'val r = {expr}', f'println("got {text}")']
    return [f'println("got {text}")']


# way: (declarations before main, statements of the body). V stands for the
# value: the match, or the construction of its arm. T is the type.
def way(name, kind):
    T = KINDS[kind][0]
    g = []       # top-level declarations
    b = []       # body
    if name == 'push':
        b = [f'var xs: [{T}] = []', 'xs.push(@V@)', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    elif name == 'push_twice':
        b = [f'var xs: [{T}] = []', 'xs.push(@V@)', 'xs.push(@W@)', 'println("kept {xs.len()}")']
    elif name == 'insert':
        b = [f'var xs: [{T}] = []', 'xs.insert(0, @V@)', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    elif name == 'list_literal':
        b = ['val xs = [@V@]', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    elif name == 'list_literal_typed':
        b = [f'val xs: [{T}] = [@V@, @W@]', 'println("kept {xs.len()}")'] + show(kind, 'xs[1]')
    elif name == 'tuple_literal':
        b = ['val t = (@V@, 7)', 'val (ta, tb) = t', 'println("kept {tb}")']
    elif name == 'field':
        g = [f'object Keep {{\n    val v: {T}\n    val n: Int\n}}']
        b = ['val h = Keep(@V@, 3)', 'println("kept {h.n}")'] + show(kind, 'h.v')
    elif name == 'field_two':
        g = [f'object Keep2 {{\n    val a: {T}\n    val b: {T}\n}}']
        b = ['val h = Keep2(@V@, @W@)', 'println("kept")'] + show(kind, 'h.b')
    elif name == 'field_nested':
        g = [f'object Keep {{\n    val v: {T}\n    val n: Int\n}}', 'object Outer {\n    val k: Keep\n}']
        b = ['val h = Outer(Keep(@V@, 3))', 'println("kept {h.k.n}")'] + show(kind, 'h.k.v')
    elif name == 'field_generic':
        g = ['object Cell[E] {\n    val v: E\n}']
        b = [f'val h = Cell[{T}](@V@)', 'println("kept")'] + show(kind, 'h.v')
    elif name == 'payload':
        g = [f'enum Carry {{\n    Has({T}),\n    Nothing,\n}}']
        b = ['val c = Carry.Has(@V@)', 'println("kept")',
             'match c {', '    Carry.Has(p) -> { println("has") }', '    Carry.Nothing -> { println("nothing") }', '}']
    elif name == 'result_ok':
        g = [f'func give(k: Int) -> Result[{T}, String] {{\n    if k < 0 {{ return Result.Err("negative") }}\n'
             f'    return Result.Ok(@V@)\n}}']
        b = ['val c = give(k)', 'println("kept {c.is_ok()}")']
    elif name == 'map_put':
        b = [f'var m: Map[String, {T}] = Map()', 'm.put("a", @V@)', 'println("kept {m.len()}")']
    elif name == 'reduce_start':
        g = [f'func step(a: {T}, i: Int) -> {T} {{ return a }}']
        b = ['val e: [Int] = []', 'val u = e.reduce(@V@, step)', 'println("kept")'] + show(kind, 'u')
    elif name == 'reduce_start_run':
        g = [f'func step(a: {T}, i: Int) -> {T} {{ return a }}']
        b = ['val e = [1, 2]', 'val u = e.reduce(@V@, step)', 'println("kept")'] + show(kind, 'u')
    elif name == 'reduce_start_fresh':
        g = [f'func fresh(a: {T}, i: Int) -> {T} {{ return {KINDS[kind][1](8)} }}']
        b = ['val e = [1, 2]', 'val u = e.reduce(@V@, fresh)', 'println("kept")'] + show(kind, 'u')
    elif name == 'returned_field':
        g = [f'object Keep {{\n    val v: {T}\n    val n: Int\n}}',
             'func build(k: Int) -> Keep {\n    return Keep(@V@, k)\n}']
        b = ['val h = build(k)', 'println("kept {h.n}")'] + show(kind, 'h.v')
    elif name == 'through_hidden':
        g = ['func pick(k: Int) -> Result[Int, String] {\n    if k < 0 { return Result.Err("negative") }\n'
             '    return Result.Ok(k)\n}']
        b = ['val r = @V@', 'println("kept")'] + show(kind, 'r')
    elif name == 'loop_push':
        b = [f'var xs: [{T}] = []', 'for j in range(3) {', '    xs.push(@V@)', '    println("round {j}")', '}',
             'println("kept {xs.len()}")']
    elif name == 'arm_returns':
        g = [f'func load(k: Int) -> Int {{\n    var xs: [{T}] = []\n    xs.push(@R@)\n    println("kept {{xs.len()}}")\n'
             f'    return xs.len()\n}}']
        b = ['println("first {load(1)}")', 'println("second {load(5)}")']
    elif name == 'lambda_body':
        b = ['val add = func(j: Int) {', f'    var ys: [{T}] = []', '    ys.push(@V@)',
             '    println("added {j} {ys.len()}")', '}', 'add(1)', 'add(2)', 'println("kept")']
    elif name == 'generic_body':
        g = [f'func twice[E](e: E, k: Int) -> Int {{\n    var xs: [{T}] = []\n    xs.push(@V@)\n    xs.push(@W@)\n'
             f'    return xs.len()\n}}']
        b = ['println("kept {twice[Int](4, k)} {twice[String]("s", k)}")']
    elif name == 'method_body':
        g = [f'object Store {{\n    var xs: [{T}]\n    init() {{ self.xs = [] }}\n    func add(k: Int) {{\n        self.xs.push(@V@)\n    }}\n}}']
        b = ['var s = Store()', 's.add(k)', 's.add(k)', 'println("kept {s.xs.len()}")']
    elif name == 'nested_match':
        b = [f'var xs: [{T}] = []', 'xs.push(@N@)', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    elif name == 'block_arm':
        b = [f'var xs: [{T}] = []', 'xs.push(@B@)', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    elif name == 'optional_field':
        g = [f'object MaybeKeep {{\n    val v: {T}?\n    val n: Int\n}}']
        b = ['val h = MaybeKeep(@V@, 3)', 'println("kept {h.n} {h.v != null}")']
    elif name == 'optional_push':
        b = [f'var xs: [{T}?] = []', 'xs.push(@V@)', 'println("kept {xs.len()}")']
    elif name == 'returned_tuple':
        g = [f'func both(k: Int) -> ({T}, Int) {{\n    return (@V@, k)\n}}']
        b = ['val (ta, tb) = both(k)', 'println("kept {tb}")']
    elif name == 'shared_cell':
        b = ['val h = shared @V@', 'println("kept")']
    elif name == 'heap_cell':
        b = ['val h = heap @V@', 'println("kept")', 'free h']
    elif name == 'box':
        b = ['val h = Box(@V@)', 'println("kept")']
    elif name == 'mutex':
        b = ['val h = Mutex(@V@)', 'println("kept")']
    elif name == 'channel_send':
        b = [f'val ch = Channel[{T}](2)', 'ch.send(@V@)', 'println("kept")']
    elif name == 'set_method':
        b = [f'var xs: [{T}] = [@W@]', 'xs.set(0, @V@)', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    # A place that is assigned receives the value from each arm: no hidden
    # binding.
    elif name == 'assign_element':
        b = [f'var xs: [{T}] = [@W@]', 'xs[0] = @V@', 'println("kept {xs.len()}")'] + show(kind, 'xs[0]')
    elif name == 'assign_var':
        b = ['var v = @W@', 'v = @V@', 'println("kept")'] + show(kind, 'v')
    # Positions that lend the value or read it: nothing is copied and the
    # binding keeps the value to the end of its block.
    elif name == 'lent_parameter':
        g = [f'func look(v: {T}) -> Int {{ return 1 }}']
        b = ['val n = look(@V@)', 'println("lent {n}")']
    elif name == 'kept_by_callee':
        g = [f'object Keep {{\n    val v: {T}\n    val n: Int\n}}', f'func keep(v: {T}) -> Keep {{ return Keep(v, 1) }}']
        b = ['val h = keep(@V@)', 'println("kept {h.n}")']
    else:
        raise SystemExit(name)
    return g, b


KEPT = ['push', 'push_twice', 'insert', 'list_literal', 'list_literal_typed', 'tuple_literal', 'field',
        'field_two', 'field_nested', 'field_generic', 'payload', 'result_ok', 'map_put', 'reduce_start',
        'reduce_start_run', 'reduce_start_fresh', 'returned_field', 'through_hidden', 'loop_push', 'arm_returns', 'lambda_body',
        'generic_body', 'method_body', 'nested_match', 'block_arm', 'optional_field', 'optional_push',
        'returned_tuple', 'shared_cell', 'heap_cell', 'box', 'mutex', 'channel_send', 'set_method',
        'assign_element', 'assign_var']
LENT = ['lent_parameter', 'kept_by_callee']
WAYS = KEPT + LENT

# A cell that has no program: the reason.
SKIP = {}
# A list cannot hold tuples (E0202).
for _w in ('push', 'push_twice', 'insert', 'list_literal', 'list_literal_typed', 'loop_push', 'arm_returns',
           'lambda_body', 'generic_body', 'method_body', 'nested_match', 'block_arm', 'map_put',
           'optional_push', 'set_method', 'assign_element'):
    SKIP[('tuple', _w)] = 'a list cannot hold tuples'
SKIP[('shared', 'shared_cell')] = '`shared` of a handle fails in the C compiler or leaks (#2684)'
SKIP[('shared', 'heap_cell')] = '`heap` of a handle fails in the C compiler (#2393)'
SKIP[('int', 'heap_cell')] = 'heap cannot allocate a number (E0202)'


def values(kind, name, as_match):
    """The texts V, W, R, N and B stand for."""
    C = KINDS[kind][1]
    if name == 'through_hidden':
        # `val r = match ... { Ok(r) -> ... }`: the match names the binding
        # it initializes, so a hidden binding receives the value.
        if as_match:
            return {'V': 'match pick(k) {\n        Result.Ok(r) -> ' + C(1) + '\n        Result.Err(r) -> ' + C(2) + '\n    }'}
        return {'V': C(1)}
    if not as_match:
        return {'V': C(1), 'W': C(3), 'R': C(1), 'N': C(1), 'B': C(1)}
    return {
        'V': f'match k {{\n        1 -> {C(1)}\n        else -> {C(2)}\n    }}',
        'W': f'match k {{\n        2 -> {C(4)}\n        else -> {C(3)}\n    }}',
        'R': f'match k {{\n        1 -> {C(1)}\n        else -> return 0\n    }}',
        'N': f'match k {{\n        1 -> match k + 1 {{\n            2 -> {C(1)}\n            else -> {C(5)}\n        }}\n        else -> {C(2)}\n    }}',
        'B': f'match k {{\n        1 -> {{\n            println("arm")\n            {C(1)}\n        }}\n        else -> {C(2)}\n    }}',
    }


def program(kind, name, as_match):
    g, b = bodies(kind, name, as_match)
    out = PRE + HELP.get(kind, '')
    for d in g:
        out += d + '\n'
    out += 'func main() {\n    val k = 1\n'
    for x in b:
        out += '    ' + x + '\n'
    out += '    println("end")\n}\n'
    return out


def bodies(kind, name, as_match):
    """The declarations and the statements of one cell, with its values."""
    g, b = way(name, kind)
    vals = values(kind, name, as_match)
    if not as_match and name == 'arm_returns':
        g = [x.replace('    xs.push(@R@)', '    if k != 1 { return 0 }\n    xs.push(@R@)') for x in g]
    if not as_match and name == 'block_arm':
        b = b[0:1] + ['println("arm")'] + b[1:]

    def fill(text):
        for key, v in vals.items():
            text = text.replace('@' + key + '@', v)
        return text
    return [fill(d) for d in g], [fill(x) for x in b]


def fixture(kind, as_match):
    """One program with every position that keeps a value of this kind."""
    out = PRE + HELP.get(kind, '')
    seen = set()
    funcs = ''
    calls = ''
    for name in KEPT:
        if (kind, name) in SKIP or (kind, name) in FIXTURE_SKIP:
            continue
        g, b = bodies(kind, name, as_match)
        for d in g:
            if d not in seen:
                seen.add(d)
                out += d + '\n'
        funcs += f'func at_{name}() {{\n    val k = 1\n'
        for x in b:
            funcs += '    ' + x.replace('\n', '\n    ') + '\n'
        funcs += '}\n'
        calls += f'    println("-- {name}")\n    at_{name}()\n'
    return out + funcs + 'func main() {\n' + calls + '    println("end")\n}\n'


# Cells with a program that are left out of the fixtures: the reason.
FIXTURE_SKIP = {}
for _k in ('res', 'pair', 'tuple', 'opt', 'enum', 'farr', 'string', 'named', 'shared', 'closure', 'int',
           'list', 'iface', 'tok', 'bag'):
    FIXTURE_SKIP[(_k, 'field_generic')] = 'E0399 for a match in the construction of a generic object written with its type argument (#3046)'
FIXTURE_SKIP[('opt', 'optional_field')] = 'an optional of an optional'
FIXTURE_SKIP[('opt', 'optional_push')] = 'an optional of an optional'
FIXTURE_SKIP[('opt', 'shared_cell')] = 'a handle to an optional (E0302)'
FIXTURE_SKIP[('closure', 'optional_field')] = 'an optional function value in a field'
FIXTURE_SKIP[('closure', 'optional_push')] = 'a list of optional function values'
FIXTURE_SKIP[('closure', 'shared_cell')] = 'a function value in a shared cell is never released (#3045)'
for _k in ('list', 'iface', 'tok', 'bag'):
    FIXTURE_SKIP[(_k, 'tuple_literal')] = 'taking a tuple binding apart copies its elements (E0286, E0328)'
    FIXTURE_SKIP[(_k, 'reduce_start')] = FIXTURE_SKIP[(_k, 'reduce_start_run')] = \
        'the function returns its parameter, a copy (E0286, E0328)'
FIXTURE_SKIP[('tok', 'reduce_start_fresh')] = 'reduce copies a nocopy start value (E0286, #2153)'
FIXTURE_SKIP[('list', 'block_arm')] = 'a list literal after a call reads as its subscript (E0388)'
FIXTURE_SKIP[('iface', 'heap_cell')] = 'heap of an interface value fails in the C compiler (#2939)'
FIXTURE_KINDS = ['res', 'pair', 'tuple', 'opt', 'enum', 'farr', 'string', 'named', 'shared', 'closure',
                 'list', 'iface', 'tok', 'bag']


def write_fixtures(ironc, out_dir):
    import tempfile
    ironc = os.path.abspath(ironc)
    work = tempfile.mkdtemp(prefix='mvm-')
    for kind in FIXTURE_KINDS:
        dst = os.path.join(out_dir, f'kept_{kind}.iron')
        with open(dst, 'w') as fh:
            fh.write(fixture(kind, True))
        subprocess.run([ironc, 'fmt', dst], check=True, stdout=subprocess.DEVNULL)
        src = os.path.join(work, f'kept_{kind}_construction.iron')
        with open(src, 'w') as fh:
            fh.write(fixture(kind, False))
        state, text = build_run(ironc, src, work)
        if state != 'exit:0':
            print(text)
            raise SystemExit(f'{kind}: the program with the constructions in place: {state}')
        with open(dst[:-5] + '.expected', 'w') as fh:
            fh.write(text)
        print(f'kept_{kind}: {text.count(chr(10))} lines expected')
    return 0


def cells():
    for kind in KINDS:
        for name in WAYS:
            if (kind, name) in SKIP:
                continue
            yield kind, name


def write_programs(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    n = 0
    for kind, name in cells():
        for tag, as_match in (('m', True), ('f', False)):
            with open(os.path.join(out_dir, f'{kind}__{name}.{tag}.iron'), 'w') as fh:
                fh.write(program(kind, name, as_match))
        n += 1
    return n


def build_run(ironc, src, work):
    exe = os.path.join(work, os.path.basename(src)[:-5] + '.bin')
    try:
        p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=300, cwd=work)
    except subprocess.TimeoutExpired:
        return 'build-timeout', ''
    if p.returncode != 0:
        text = p.stdout.decode('utf-8', 'replace')
        codes = sorted({w[6:11] for w in text.split() if w.startswith('error[E')})
        return 'rejected:' + ','.join(codes) if codes else 'c-failure', text
    try:
        r = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    except subprocess.TimeoutExpired:
        return 'run-timeout', ''
    return f'exit:{r.returncode}', r.stdout.decode('utf-8', 'replace')


def compare(ironc, out_dir):
    import concurrent.futures
    import tempfile
    ironc = os.path.abspath(ironc)
    write_programs(out_dir)
    work = tempfile.mkdtemp(prefix='mvm-')
    todo = [(k, n) for k, n in cells()]

    def one(cell):
        kind, name = cell
        m = build_run(ironc, os.path.join(os.path.abspath(out_dir), f'{kind}__{name}.m.iron'), work)
        f = build_run(ironc, os.path.join(os.path.abspath(out_dir), f'{kind}__{name}.f.iron'), work)
        return cell, m, f
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
        for (kind, name), m, f in ex.map(one, todo):
            if m == f and m[0] == 'exit:0':
                state = 'same'
            elif m[0] != 'exit:0' or f[0] != 'exit:0':
                state = f'match {m[0]} / construction {f[0]}'
            else:
                state = 'DIFFERENT'
                bad += 1
            print(f'{kind:8} {name:20} {state}')
            with open(os.path.join(out_dir, f'{kind}__{name}.m.out'), 'w') as fh:
                fh.write(m[0] + '\n' + m[1])
            with open(os.path.join(out_dir, f'{kind}__{name}.f.out'), 'w') as fh:
                fh.write(f[0] + '\n' + f[1])
    print(f'{bad} cells differ')
    return 1 if bad else 0


def main():
    if len(sys.argv) == 4 and sys.argv[1] == 'fixtures':
        return write_fixtures(sys.argv[2], sys.argv[3])
    if len(sys.argv) == 3 and sys.argv[1] == 'programs':
        print(write_programs(sys.argv[2]), 'cells')
        return 0
    if len(sys.argv) == 4 and sys.argv[1] == 'compare':
        return compare(sys.argv[2], sys.argv[3])
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main())
