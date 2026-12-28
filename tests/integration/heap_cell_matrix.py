#!/usr/bin/env python3
"""A `heap` cell is checked before it is used or given back (#2978, #2979,
#2980): every kind of value a cell holds by what is done with the cell.

A binding made with `heap` or `heap(in: a)` is a handle: the address of the
cell and its generation. Every use of the binding asks whether the
generation is live, and `free` asks it before the drop of the value runs.
Before the change `free` ran the drop of an object, a map or a set on the
cell the first `free` gave back; a method of a list, a map, a set or an
interface value, a view, `heap(in: k)` and `in k { }` read a freed or reset
cell; a slot that held a heap and then an arena cell was not checked at
all; and `free` gave an arena's memory to free().

  live    the cell is used, then freed: the program runs to its end
  stale   the cell is freed, then used: "stale pointer dereference"
  reset   an arena cell is used after `reset()`: "stale pointer dereference (arena)"
  mixed   the same for a `var` that held a heap cell first
  mixlive such a `var`, used while the arena's cell is live
  twice   the cell is freed twice: the drop runs once, then the stop
  arena   `free` of a cell of an arena, through a `var` or in an `in` block:
          "free of a value allocated in an arena", and nothing is dropped
  flow    a loop, a branch, a callee or an argument between check and use

Each cell is a function of a program, chosen by its argument, that is
built without the checker, with --release and with --no-optimize: exactly
the stop of the table, with its place in the program, and in the default
build, under valgrind, no invalid access and no uninitialised read.
Usage: heap_cell_matrix.py IRONC [--jobs N]
"""
import argparse, concurrent.futures, os, re, resource, shutil, subprocess, sys, tempfile

LONG = '"a string long enough to live on the heap, certainly"'
DECLS = '''interface Shape {
    readonly func area() -> Int
    func step() -> Int
}
object Num impl Shape {
    var x: Int
    init(x: Int) {
        self.x = x
    }
    readonly func area() -> Int { return self.x }
    func step() -> Int {
        self.x += 1
        return self.x
    }
    func bump() { self.x += 1 }
}
object Tag {
    val xs: [String]
    val name: String
    drop { println("drop {self.name} {self.xs.len()}") }
}
object Own {
    val s: String
}
object Has {
    val n: Num
}
enum Pick {
    One(String),
    None,
}
func long(i: Int) -> String { return "{i} a string long enough to live on the heap" }
func table() -> Map[String, String] {
    var m = Map[String, String]()
    m.put("key", long(1))
    return m.take()
}
func names() -> Set[String] {
    var s = Set[String]()
    s.add("key")
    return s.take()
}
func maybe(b: Bool) -> String? {
    if b { return long(2) }
    return null
}
func fixed() -> [String; 2] { return [long(3), long(4)] }
func shape() -> Shape { return Num(5) }
func call() -> func() -> Int {
    val s = long(6)
    return func() -> Int { return s.len() }
}
func by_value(n: Num) -> Int { return n.x }
func as_shape(s: Shape) -> Int { return s.area() }
func by_pointer(p: *Num) -> Int { return p.x }
func grow(var xs: [String]) { xs.push("b") }
func put_one(var m: Map[String, String]) { m.put("b", "c") }
func wipe(a: Arena) { a.reset() }
func run(f: func() -> Void) { f() }
func first(xs: [String]) -> String { return xs[0] }
func size(s: String) -> Int { return s.len() }
func text_of(p: Pick) -> String {
    return match p {
        Pick.One(s) -> s
        else -> "none"
    }
}
func second(t: (String, Int)) -> Int {
    val (a, b) = t
    return b
}
func made_in(a: Arena, ends: Bool) -> Shape {
    val k = heap(in: a) Num(5)
    if ends { a.reset() }
    return k
}
'''


def show(e):
    return f'println("{{{e}}}")'


# kind: (what is allocated, {use: statement on the var `k`})
KINDS = {
    'object': (f'Tag([{LONG}], "one")', {
        'field': show('k.name'), 'part': show('k.xs.len()'), 'element': show('k.xs[0]'),
        'copy': 'val c = k.copy()\n    println("{c.name}")'}),
    'number': ('Num(1)', {
        'field': show('k.x'), 'set': 'k.x = 5', 'add': 'k.x += 1', 'method': 'k.bump()',
        'by_value': show('by_value(k)'), 'by_pointer': show('by_pointer(k)'),
        'pointer': 'val p: *Num = k\n    println("{p.x}")',
        'to_interface': 'val s: Shape = k\n    println("{s.area()}")',
        'interface_argument': show('as_shape(k)'),
        'binding': 'val c = k\n    println("{c.x}")',
        'assign': 'var c = Num(4)\n    c = k\n    println("{c.x}")',
        'in_field': 'val h = Has(k)\n    println("{h.n.x}")',
        'in_list': 'var l = [Num(3)]\n    l.push(k)\n    l[0] = k\n    println("{l[1].x}")',
        'in_literal': 'val l = [k]\n    println("{l[0].x}")',
        'in_map': 'var m = Map[Int, Num]()\n    m.put(1, k)\n    println("{m.len()}")',
        'in_shared': 'val s = shared k\n    println("{s.x}")',
        'in_heap': 'val s = heap k\n    println("{s.x}")\n    free s',
        'in_lambda': 'val f = func() -> Int { return k.area() }\n    println("{f()}")'}),
    'list': (f'[{LONG}]', {
        'len': show('k.len()'), 'push': 'k.push("b")', 'pop': 'val c = k.pop()\n    println("{c}")',
        'get': show('k.get(0)'), 'contains': show('k.contains("b")'),
        'copy': 'val c = k.copy()\n    println("{c.len()}")', 'take': 'val c = k.take()\n    println("{c.len()}")',
        'clear': 'k.clear()', 'view': show('k.view().len()'),
        'view_loop': 'for s in k.view() { println(s) }', 'view_mut': 'for s in k.view_mut() { println(s) }',
        'var_argument': 'grow(k)', 'element': show('k[0]'), 'set': 'k[0] = long(7)', 'loop': 'for s in k { println(s) }',
        'argument': show('first(k)'), 'assign': f'k = [{LONG}, "b"]', 'slice': show('k[0..1].len()'),
        'in_lambda': 'run(func() -> Void { println(first(k)) })',
        'assign_in_lambda': 'run(func() -> Void { k = [long(8)] })'}),
    'ints': ('[3, 1, 2]', {
        'sum': show('k.sum()'), 'sort': 'k.sort()', 'reverse': 'k.reverse()',
        'add': 'k[1] += 4', 'stages': show('k.map(func(v: Int) -> Int { return v + 1 }).sum()'),
        'push_loop': 'for i in range(3) { k.push(i) }'}),
    'map': ('table()', {
        'len': show('k.len()'), 'get': show('k.get("key")'), 'put': 'k.put("a", "b")', 'has': show('k.has("a")'),
        'loop': 'for (a, b) in k { println("{a}") }', 'keys': 'val c = k.keys()\n    println("{c.len()}")',
        'remove': 'k.remove("key")', 'clear': 'k.clear()', 'copy': 'val c = k.copy()\n    println("{c.len()}")',
        'var_argument': 'put_one(k)', 'in_lambda': 'val f = func() -> Int { return k.len() }\n    println("{f()}")',
        'in_task': 'val t = spawn("t") { return k.len() }\n    println("{await t}")'}),
    'set': ('names()', {
        'len': show('k.len()'), 'has': show('k.has("a")'), 'add': 'k.add("b")', 'loop': 'for a in k { println(a) }',
        'values': 'val c = k.values()\n    println("{c.len()}")', 'remove': 'k.remove("key")'}),
    'interface': ('shape()', {
        'method': show('k.step()'), 'argument': show('as_shape(k)'), 'assign': 'k = Num(8)',
        'match': 'match k {\n        Num(n) -> { println("{n.x}") }\n    }',
        'narrowed': 'if k is Num { println("{k.x}") }', 'copy': 'val c = k.copy()\n    println("{c.area()}")'}),
    'arena': ('Arena(4096)', {
        'used': show('k.used()'), 'reset': 'k.reset()',
        'heap_in': 'val z = heap(in: k) Num(3)\n    println("{z.x}")',
        'in_block': 'in k {\n        val z = heap Num(3)\n        println("{z.x}")\n    }'}),
    'text': ('long(1)', {
        'len': show('k.len()'), 'print': 'println(k)', 'join': 'println(k + "c")', 'equal': show('k == "c"'),
        'argument': show('size(k)'), 'binding': 'val c = k\n    println(c)', 'assign': 'k = long(9)',
        'append': 'k += "c"', 'in_lambda': 'val f = func() -> Int { return k.len() }\n    println("{f()}")',
        'assign_in_lambda': 'val f = func() -> Void { k = long(8) }\n    f()'}),
    'owner': ('Own(long(1))', {'field': show('k.s')}),
    'enum': ('Pick.One(long(1))', {
        'match': 'match k {\n        Pick.One(s) -> { println(s) }\n        else -> { println("none") }\n    }',
        'argument': 'println(text_of(k))', 'binding': 'val c = k\n    println(text_of(c))',
        'assign': 'k = Pick.One(long(9))'}),
    'tuple': ('(long(1), 1)', {
        'parts': 'val (s, n) = k\n    println("{s} {n}")', 'argument': show('second(k)'),
        'binding': 'val c = k\n    println("{second(c)}")', 'assign': 'k = (long(9), 2)'}),
    'optional': ('maybe(true)', {
        'test': show('k == null'), 'narrowed': 'if k != null { println(k) }',
        'binding': 'val c = k\n    println("{c == null}")', 'assign': 'k = null'}),
    'fixed': ('fixed()', {
        'element': show('k[0]'), 'set': 'k[1] = long(9)', 'loop': 'for s in k { println(s) }',
        'binding': 'val c = k\n    println("{c[0]}")', 'assign': 'k = fixed()'}),
    'closure': ('call()', {'call': show('k()'), 'binding': 'val f = k\n    println("{f()}")', 'assign': 'k = call()'}),
    'box': ('Box(Own(long(1)))', {}),
}
PART = 25   # cells in one program: the C compiler is slow on one with all of them
STALE = 'iron: stale pointer dereference\n'
STALE_ARENA = 'iron: stale pointer dereference (arena)\n'
IN_ARENA = 'iron: free of a value allocated in an arena\n'
END = 'println("end")'

# name: (body, the stop, what is printed before it; None for any)
FLOW = {
    'loop': ('val k = heap [1, 2]\n    for i in range(3) {\n        println("{i} {k.len()}")\n        if i == 1 { free k }\n    }',
             STALE, '0 2\n1 2\n'),
    'condition': ('var k = heap [1]\n    var i = 0\n    while k.len() < 5 {\n        k.push(1)\n        i += 1\n'
                  '        if i == 2 { free k }\n    }', STALE, ''),
    'branch': ('val k = heap [1]\n    val again = k.len() == 1\n    if again { free k }\n    println("{k.len()}")\n'
               '    if not again { free k }', STALE, ''),
    'callee': ('val a = Arena(4096)\n    val k = heap(in: a) [1]\n    println("{k.len()}")\n    wipe(a)\n'
               '    println("{k.len()}")', STALE_ARENA, '1\n'),
    'argument': ('val a = Arena(4096)\n    var k = heap(in: a) [1]\n    val f = func() -> Int {\n        a.reset()\n'
                 '        return 7\n    }\n    k.push(f())', STALE_ARENA, ''),
    'inlined': ('val k = heap Num(1)\n    free k\n    println("{by_value(k)}")', STALE, ''),
    'returned': ('val a = Arena(4096)\n    println("{made_in(a, false).area()}")\n    println("{made_in(a, true).area()}")',
                 STALE_ARENA, '5\n'),
    'deferred': (f'val k = heap Tag([{LONG}], "one")\n    defer free k\n    free k\n    println("body")',
                 STALE, 'drop one 1\nbody\nend\n'),
    'deferred_arena': (f'val a = Arena(4096)\n    in a {{\n        val k = heap(allow_drop_skip: true) Tag([{LONG}], "one")\n'
                       '        defer free k\n        println("body {k.name}")\n    }', IN_ARENA, 'body one\n'),
    'new_cell': ('var k = heap [1]\n    free k\n    k = heap [1, 2]\n    println("{k.len()}")\n    free k', None, '2\nend\n'),
}


def cells():
    out = []
    for kind, (made, uses) in KINDS.items():
        whole = kind != 'interface'   # (#2939: only a method on the place builds)
        dropped = 'drop one 1\n' if kind == 'object' else ''
        arena = f'heap(in: a, allow_drop_skip: true) {made}'
        first = f'val a = Arena(9000)\n    var k = heap {made}\n    free k\n    k = {arena}\n'
        rows = []
        rows.append((f'{kind}.once', f'val k = heap {made}\n    free k', None, dropped + 'end\n'))
        rows.append((f'{kind}.twice', f'val k = heap {made}\n    for i in range(2) {{\n        println("free {{i}}")\n'
                    '        free k\n    }', STALE, 'free 0\n' + dropped + 'free 1\n'))
        rows.append((f'{kind}.arena_var', f'{first}    println("made")\n    free k', IN_ARENA, dropped + 'made\n'))
        rows.append((f'{kind}.arena_block', f'val a = Arena(9000)\n    in a {{\n        val k = heap(allow_drop_skip: true) '
                    f'{made}\n        free k\n    }}', IN_ARENA, ''))
        rows.append((f'{kind}.arena_reset', f'{first}    a.reset()\n    println("reset")\n    free k', STALE_ARENA,
                    dropped + 'reset\n'))
        if whole: out += rows
        for use, stmt in uses.items():
            out.append((f'{kind}.live_{use}', f'var k = heap {made}\n    {stmt}\n    free k', None, None))
            out.append((f'{kind}.stale_{use}', f'var k = heap {made}\n    free k\n    {stmt}', STALE, dropped))
            out.append((f'{kind}.reset_{use}', f'val a = Arena(9000)\n    var k = {arena}\n    a.reset()\n    {stmt}',
                        STALE_ARENA, ''))
            if not whole: continue
            out.append((f'{kind}.mixed_{use}', f'{first}    a.reset()\n    {stmt}', STALE_ARENA, dropped))
            out.append((f'{kind}.mixlive_{use}', f'{first}    {stmt}', None, None))
    for name, (body, stop, printed) in FLOW.items():
        out.append((f'flow.{name}', body, stop, printed))
    return out


def names_line(work, err, text):
    """Whether the site of the stop in `err` is a line that holds `text`."""
    m = re.search(r'site: (.*):(\d+)$', err, re.M)
    if not m: return False
    with open(os.path.join(work, m.group(1))) as f:
        return text in f.read().split('\n')[int(m.group(2)) - 1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    args = ap.parse_args()
    if not shutil.which('valgrind'):
        print('heap_cell_matrix SKIPPED (no valgrind)')
        return 0
    ironc = os.path.abspath(args.ironc)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))   # most cells end in abort()
    todo = cells()
    work = tempfile.mkdtemp(prefix='heap_cells_')
    failures = []
    try:
        parts = [todo[i:i + PART] for i in range(0, len(todo), PART)]
        for p, part in enumerate(parts):
            with open(os.path.join(work, f'cells{p}.iron'), 'w') as f:
                f.write(DECLS)
                for i, (_, body, _, _) in enumerate(part):
                    f.write(f'func cell{i}() {{\n    {body}\n    {END}\n}}\n')
                f.write('func main(args: [String]) {\n    val cell = args[args.len() - 1]\n')
                for i, (name, _, _, _) in enumerate(part):
                    f.write(f'    if cell == "{name}" {{ cell{i}() }}\n')
                f.write('}\n')
        flavors = {'default': [], 'release': ['--release'], 'no-optimize': ['--no-optimize']}

        def build(job):
            flavor, p = job
            out = os.path.join(work, f'{flavor}{p}')
            r = subprocess.run([ironc, 'build', '--borrow-check=off', *flavors[flavor], f'cells{p}.iron', '-o', out], cwd=work,
                               capture_output=True, text=True)
            return flavor, None if os.path.exists(out) else r.stdout + r.stderr

        def run(job):
            flavor, p, (name, body, stop, printed) = job
            tool = ['valgrind', '-q'] if flavor == 'default' else []
            r = subprocess.run([*tool, os.path.join(work, f'{flavor}{p}'), name],
                               capture_output=True, text=True, errors='replace', timeout=300)
            why = None
            if 'Invalid ' in r.stderr or 'uninitialised' in r.stderr:
                why = 'memory error'
            elif stop is None and (r.returncode != 0 or 'end\n' not in r.stdout):
                why = f'does not run to its end (exit {r.returncode})'
            elif stop is not None and stop not in r.stderr:
                why = f'no stop "{stop.strip()}"'
            elif '<unknown>' in r.stderr:
                why = 'the stop does not name its place'
            elif 'by_value(k)' in body and stop is not None and not names_line(work, r.stderr, 'by_value(k)'):
                why = 'the stop names another line than the call'
            elif printed is not None and r.stdout != printed:
                why = f'printed {r.stdout!r}, expected {printed!r}'
            return why and f'{flavor} {name}: {why}\n{r.stderr[:600]}'

        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for flavor, log in pool.map(build, [(f, p) for f in flavors for p in range(len(parts))]):
                if log is not None:
                    failures.append(f'{flavor} does not build:\n{log[:3000]}')
            if not failures:
                failures = [w for w in pool.map(run, [(f, p, c) for f in flavors for p, part in enumerate(parts) for c in part]) if w]
    finally:
        shutil.rmtree(work)
    for w in failures[:40]:
        print('FAIL:', w)
    if failures:
        print(f'heap_cell_matrix: {len(failures)} of {len(todo) * 3} runs failed')
        return 1
    print(f'heap_cell_matrix OK ({len(todo)} cells in three builds)')
    return 0


sys.exit(main())
