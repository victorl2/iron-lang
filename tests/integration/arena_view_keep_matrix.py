#!/usr/bin/env python3
"""The memory of an arena that a view operand lies in is kept until the
operation on the view is done (#3157, manual 6.6).

The elements of an array of fixed size and of a bounded vector, and the bytes
of a short String, lie in the bytes of the value they are a field of. With
that value in an arena, `show(d.three, a)` with a `show` that resets the arena
read the value the arena handed the memory to next. The matrix:

  reach   how the value in the arena is reached: a `val` and a `var` binding,
          `in arena { }`, a pointer in a `val`, a parameter, a field, a list
          and an optional, what a call returns, a part of an object and an
          element of an array in the arena, a pointer to a part, a capture of
          a binding and of a pointer, a spawned task; and a plain `heap` value
          and a local, which are in no arena
  view    what is a view of what: an array of fixed size (written, given as it
          is, writable, a slice), a bounded vector, an array in an element of
          an array, short Strings, the bytes of one, a view a function makes
  change  what the arena does while the view is in use: it is reset, reset
          twice, restored to a save point, replaced (which frees it), reset
          and used by an operation on a view of a value made after the reset
  use     the operation: those of view_handle_keep_matrix.py (#2982)

Every change fills the arena with other values afterwards. The cells of one
view are functions of a few programs, built with --no-borrow-check and run
under valgrind: the values the view was given, no error, nothing lost.

QUIET holds functions in which nothing can change an arena while the view is
in use: their generated code keeps nothing.

Usage: arena_view_keep_matrix.py IRONC [--jobs N] [--only TEXT] [--all]
                                 [--keep DIR] [--shard K/N]
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import view_handle_keep_matrix as handles  # noqa: E402

PRE = '''object Part {
    var subs: [Int; 3]
    init(i: Int) { self.subs = [i, i + 1, i + 2] }
}
object Book {
    var n: Int
    var fixed: [Int; 4]
    var bvec: [Int; <=4]
    var parts: [Part; 2]
    var words: [String; 3]
    var short: String
    init(i: Int) {
        self.n = i
        self.fixed = [i, i + 1, i + 2, i + 3]
        self.bvec = [i, i + 1]
        self.parts = [Part(i), Part(i + 1)]
        self.words = ["w{i}", "w{i + 1}", "w{i + 2}"]
        self.short = "s{i}"
    }
}
object Shelf {
    var pad: Int
    var b: Book
    var bs: [Book; 2]
    init(i: Int) {
        self.pad = i
        self.b = Book(i)
        self.bs = [Book(i + 7), Book(i)]
    }
}
object Holder { val p: *Book }
var ar = Arena(16384)
var mark: ArenaSave = ar.save()
func refill() {
    for i in range(12) { val x = heap(in: ar, allow_drop_skip: true) Book(500 + i) }
}
func fresh() {
    ar = Arena(16384)
    val x = heap(in: ar, allow_drop_skip: true) Book(900)
    mark = ar.save()
}
func same(p: *Book) -> *Book { return p }
'''

# reach: (statements before, the value, statements around: '%' the body)
NEW = 'heap(in: ar, allow_drop_skip: true) '
REACH = {
    'val': (f'val d = {NEW}Book(1)', 'd', '%'),
    'var': (f'var d = {NEW}Book(1)', 'd', '%'),
    'inarena': ('', 'd', 'in ar {\n    val d = heap(allow_drop_skip: true) Book(1)\n%\n}'),
    'pointer': (f'val d = {NEW}Book(1)\nval p: *Book = d', 'p', '%'),
    'parameter': (f'val d = {NEW}Book(1)', 'q', None),
    'field': (f'val d = {NEW}Book(1)\nval h = Holder(d)', 'h.p', '%'),
    'list': (f'val d = {NEW}Book(1)\nval ps: [*Book] = [d]', 'ps[0]', '%'),
    'optional': (f'val d = {NEW}Book(1)\nval o: ?*Book = d', 'o', 'if o != null {\n%\n}'),
    'call': (f'val d = {NEW}Book(1)', 'same(d)', '%'),
    'part': (f'val d = {NEW}Shelf(1)', 'd.b', '%'),
    'element': (f'val d = {NEW}Shelf(1)', 'd.bs[1]', '%'),
    'interior': (f'val d = {NEW}Shelf(1)', 'q', None),
    'capture': (f'val d = {NEW}Book(1)', 'd', 'val run = func() {\n%\n}\nrun()'),
    'capturevar': (f'var d = {NEW}Book(9)', 'd',
                   f'val run = func() {{\n%\n}}\nd = {NEW}Book(1)\nrun()'),
    'capturepointer': (f'val d = {NEW}Book(1)\nval p: *Book = d', 'p', 'val run = func() {\n%\n}\nrun()'),
    'task': (f'val d = {NEW}Book(1)', 'd', 'val t = spawn("t") {\n%\n}\nawait t'),
    'heap': ('val d = heap Book(1)\ndefer free d', 'd', '%'),
    'local': ('val d = Book(1)', 'd', '%'),
}
# what `inner` is given where the value is its parameter
GIVEN = {'parameter': 'd', 'interior': 'd.b'}

# view: (the expression from the value H, the type, a read of v, what it prints)
VIEW = {
    'fixed': ('H.fixed.view()', 'View[Int]', 'v[1]', '2'),
    'plain': ('H.fixed', 'View[Int]', 'v[1]', '2'),
    'mut': ('H.fixed.view_mut()', 'ViewMut[Int]', 'v[1]', '2'),
    'slice': ('H.fixed.view().slice(1, 3)', 'View[Int]', 'v[0]', '2'),
    'bvec': ('H.bvec.view()', 'View[Int]', 'v[1]', '2'),
    'nested': ('H.parts[1].subs.view()', 'View[Int]', 'v[0]', '2'),
    'ofview': ('H.parts.view()[1].subs.view()', 'View[Int]', 'v[0]', '2'),
    'words': ('H.words.view()', 'View[String]', 'v[1]', 'w2'),
    'bytes': ('H.short.bytes()', 'View[UInt8]', 'v[1]', '49'),
    'made': ('mid(H.fixed.view())', 'View[Int]', 'v[0]', '2'),
    'madearray': ('mida(H.fixed)', 'View[Int]', 'v[0]', '2'),
    'madebytes': ('tail(H.short)', 'View[UInt8]', 'v[0]', '49'),
}

CHANGE = {
    'reset': 'ar.reset()\nrefill()',
    'twice': 'ar.reset()\nrefill()\nar.reset()\nrefill()',
    'restore': 'ar.restore(mark)\nrefill()',
    'replaced': 'ar = Arena(16384)\nrefill()',
    'nested': (f'ar.reset()\nval e = {NEW}Book(700)\nbelow(e.fixed)\nar.reset()\nrefill()'),
}

FUNCS = (handles.FUNCS[handles.FUNCS.index('func show('):] + '''func mid(v: View[Int]) -> View[Int] { return v.slice(1, 3) }
func mida(xs: [Int; 4]) -> View[Int] { return xs.view().slice(1, 3) }
func tail(s: String) -> View[UInt8] { return s.bytes().slice(1, 2) }
func below(v: View[Int]) {
    ar.reset()
    refill()
    if v[2] != 702 { println("below read {v[2]}") }
}
func kept(v: VT, f: func() -> Void) -> String {
    f()
    return "{READ}"
}
func looked(v: VT, n: Int, k: Int) -> Int { return k }
''')
# the functions that take the view themselves, from a pointer they are given
OUTER = '''func back(p: *Book, f: func() -> Void) -> String { return kept(PV, f) }
func trying(p: *Book, n: Int, f: func() -> Int, k: Int) -> Result[Int, String] {
    return Result.Ok(looked(PV, f(), try may(k)))
}
func tried(p: *Book, f: func() -> Int, k: Int) -> String {
    match trying(p, 1, f, k) {
        Result.Ok(_) -> return "Ok"
        Result.Err(_) -> return "Err"
    }
}
func deferred(p: *Book, f: func() -> Void) {
    defer { show(PV, f) }
    println("body")
}
'''
# (the uses of the other matrix whose view is of what they are given: K is
# the function of the change, N a call that makes it and gives 1)
OF_POINTER = {
    'ret': ('println(back(H, K))', ['@']),
    'tryafter': ('println(tried(H, M, 1))', ['Ok']),
    'tryfails': ('println(tried(H, M, 0))', ['Err']),
    'defer': ('deferred(H, K)', ['body', '@']),
}
USE = {k: v for k, v in handles.USE.items() if k not in ('ret', 'tryafter', 'tryfails', 'defer', 'lambda')}
USE.update(OF_POINTER)
OWN = {
    'index': ('fixed', 'println("{V[N]}")', ['2']),
    'numplus': ('fixed', 'println("{V[N] + 1}")', ['3']),
    'slicelate': ('fixed', 'println("{V.slice(N, 3)[0]}")', ['2']),
    'tolist': ('fixed', 'println("{V.slice(0, 1 + N).to_list()[1]}")', ['2']),
    'wordindex': ('words', 'println(V[N].upper())', ['W2']),
    'wordgiven': ('words', 'println("{V[1].len() + N}")', ['3']),
    'starts': ('bytes', 'val t = V.starts_with(late("s", K))\nprintln("{t}")', ['true']),
    'tostring': ('bytes', 'println("{V.slice(0, 1 + N).to_string()}")', ['s1']),
}

QUIET = [
    ('return total(d.fixed.view())', 0),
    ('return d.fixed.view()[1]', 0),
    ('return d.bvec.view().len() + d.fixed.view().slice(0, 2).len()', 0),
    ('return total(q.fixed.view()) + total(q.parts[1].subs.view())', 0),
    ('if d.short.bytes().starts_with("s".bytes()) { return 1 }\n    return 0', 0),
    ('return ran(d.fixed.view(), chg)', 1),
    ('return ran(q.fixed.view(), chg)', 1),
    ('return ran(l.fixed.view(), chg)', 0),
    ('return ran(g.nums.view(), chg)', 0),
]


def indent(text, by='    '):
    return ''.join(by + l + '\n' if l else '\n' for l in text.rstrip('\n').split('\n'))


def quiet(ironc, work):
    d = os.path.join(work, 'quiet')
    os.makedirs(d)
    src = PRE + ('object Nums {\n    var nums: [Int]\n    init() { self.nums = [1, 2] }\n}\n'
                 'var g = Nums()\nfunc chg() { ar.reset() }\n'
                 'func total(v: View[Int]) -> Int {\n    var t = 0\n'
                 '    for i in range(v.len()) { t += v[i] }\n    return t\n}\n'
                 'func ran(v: View[Int], f: func() -> Void) -> Int {\n    f()\n    return total(v)\n}\n')
    for i, (body, _) in enumerate(QUIET):
        head = f'val d = {NEW}Book(1)\n    ' if re.search(r'\bd\.', body) else 'val l = Book(1)\n    ' if re.search(r'\bl\.', body) else ''
        src += f'func quiet_{i}(q: *Book) -> Int {{\n    {head}{body}\n}}\n'
    src += ('func main() {\n    val z = Book(1)\n' +
            ''.join(f'    println("{{quiet_{i}(z)}}")\n' for i in range(len(QUIET))) + '}\n')
    with open(os.path.join(d, 'q.iron'), 'w') as f:
        f.write(src)
    b = subprocess.run([ironc, 'build', '--no-borrow-check', '--emit-c', 'q.iron', '-o', 'q'], cwd=d,
                       capture_output=True, text=True, errors='replace', timeout=300)
    made = [os.path.join(r, n) for r, _, ns in os.walk(d) for n in ns if n.endswith('.c')]
    if b.returncode or len(made) != 1:
        return ['quiet: does not build: ' + (b.stdout + b.stderr)[:600]]
    with open(made[0]) as f:
        text = f.read()
    bad = []
    for i, (body, kept) in enumerate(QUIET):
        m = re.search(r'^[^\n;]*\bIron_quiet_%d\([^\n;]*\{\n(.*?)^\}' % i, text, re.M | re.S)
        n = len(re.findall(r'iron_arena_keep\(', m.group(1))) if m else -1
        if n != kept:
            bad.append(f'quiet: {n} keeps of an arena, expected {kept}: `{body}`')
    return bad


def cell_code(k, reach, view, change, use):
    """The function `c_K` of a cell and what it prints, or None."""
    take, _, _, prints = VIEW[view]
    before, value, around = REACH[reach]
    if use in OWN:
        if OWN[use][0] != view:
            return None
        _, stmt, out = OWN[use]
    else:
        stmt, out = USE[use]
        if use in OF_POINTER and (reach not in ('val', 'pointer', 'part', 'capturepointer')):
            return None
    # a writable view is of a place that may be written, one at a time
    if view == 'mut' and (reach not in ('var', 'capturevar') or use in ('binop', 'nest') or use in OF_POINTER):
        return None
    # an `init` takes no list for a view
    if view == 'plain' and use == 'made':
        return None
    # the function of the change resets the arena under a task: one thread at
    # a time, the task is awaited
    body = (stmt.replace('V2', '\x01').replace('V', '\x01').replace('K', '\x03').replace('N', '\x04')
            .replace('M', '\x05').replace('H', value) if use != 'made' else
            'val m = Made(\x01, \x04)\nprintln(m.text)')
    if use == 'method':
        body = 'Shower().look(\x01, \x04)'
    body = (body.replace('\x01', take.replace('H', value)).replace('\x03', f'chg_{change}')
            .replace('\x04', f'chgn_{change}()').replace('\x05', f'chgn_{change}'))
    text = ''
    if around is None:
        text = f'func inner_{k}(q: *Book) {{\n{indent(body)}}}\n'
        body = f'inner_{k}({GIVEN[reach]})'
    else:
        pad = '    ' if around != '%' else ''
        body = around.replace('%', indent(body, pad).rstrip('\n'))
    text += f'func c_{k}() {{\n    fresh()\n{indent(before) if before else ""}{indent(body)}}}\n'
    want = [l.replace('@', prints) for l in out] if out is not None else None
    if use == 'binop':
        n = {'fixed': 4, 'plain': 4, 'slice': 2, 'bvec': 2, 'nested': 3, 'ofview': 3, 'words': 3, 'bytes': 2,
             'made': 2, 'madearray': 2, 'madebytes': 1}[view]
        want = [str(2 * n + 1)]
    if use == 'nest':
        want = [f'{prints} {len(prints)}']
    return text, want


def cells(everything, only):
    for view in VIEW:
        for reach in REACH:
            for change in CHANGE:
                for use in list(USE) + list(OWN):
                    cell = f'{reach}-{view}-{change}-{use}'
                    if only and only not in cell:
                        continue
                    plain = ((reach == 'val') + (view == 'plain') + (change == 'reset') +
                             (use == 'given' or use in OWN))
                    if not everything and not only and plain < 3 and zlib.crc32(cell.encode()) % 24:
                        continue
                    yield view, (cell, reach, view, change, use)


def program(view, group):
    _, vt, read, _ = VIEW[view]
    src = PRE + (FUNCS + (OUTER if view != 'mut' else '')).replace('VT', vt).replace('READ', read).replace(
        'PV', VIEW[view][0].replace('H', 'p'))
    for name, text in CHANGE.items():
        src += (f'func chg_{name}() {{\n{indent(text)}}}\n'
                f'func chgn_{name}() -> Int {{\n    chg_{name}()\n    return 1\n}}\n')
    want = {}
    main = ''
    for k, cell in enumerate(group):
        made = cell_code(k, *cell[1:])
        if not made:
            continue
        src += made[0]
        want[cell[0]] = made[1]
        main += f'    println("# {cell[0]}")\n    c_{k}()\n'
    return src + 'func main() {\n' + main + '}\n', want


def run(ironc, work, number, view, group):
    src, want = program(view, group)
    d = os.path.join(work, f'{view}_{number}')
    os.makedirs(d)
    with open(os.path.join(d, 'm.iron'), 'w') as f:
        f.write(src)
    where = f'{view}_{number}'
    try:
        b = subprocess.run([ironc, 'build', '--no-borrow-check', 'm.iron', '-o', 'm'], cwd=d,
                           capture_output=True, text=True, timeout=400)
        if b.returncode:
            return len(want), [f'{where} does not build: ' + (b.stdout + b.stderr)[:900]]
        v = subprocess.run(['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite',
                            '--error-exitcode=77', './m'], cwd=d, capture_output=True, text=True, errors='replace',
                           timeout=400)
    except subprocess.TimeoutExpired:
        return len(want), [f'{where} timed out']
    got, at = {}, None
    for line in v.stdout.split('\n')[:-1]:
        if line.startswith('# '):
            at = got.setdefault(line[2:], [])
        elif at is not None:
            at.append(line)
    bad = [f'{c}: printed {got.get(c)}, expected {w}' for c, w in want.items() if got.get(c) != w]
    if v.returncode or v.stderr.strip():
        bad.append(f'{where} exit {v.returncode} after {list(got)[-1:]}: ' + v.stderr[:900])
    return len(want), bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--keep', help='write the programs to this directory and leave them')
    ap.add_argument('--shard', default='0/1', help='K/N: every N-th program from the K-th on')
    a = ap.parse_args()
    if not shutil.which('valgrind'):
        print('arena_view_keep_matrix SKIPPED (no valgrind)')
        return 0
    ironc = os.path.abspath(a.ironc)
    work = a.keep or tempfile.mkdtemp(prefix='arena_view_keep_')
    os.makedirs(work, exist_ok=True)
    groups, by_view = [], {}
    for view, cell in cells(a.all, a.only):
        by_view.setdefault(view, []).append(cell)
    for view, all_of in by_view.items():
        groups += [(view, all_of[i:i + 60]) for i in range(0, len(all_of), 60)]
    k, n = map(int, a.shard.split('/'))
    total, bad = 0, []
    try:
        if not a.only and k == 0:
            bad += quiet(ironc, work)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            jobs = [pool.submit(run, ironc, work, i, view, group)
                    for i, (view, group) in enumerate(groups) if i % n == k]
            for j in jobs:
                count, why = j.result()
                total += count
                bad += why
    finally:
        if not a.keep:
            shutil.rmtree(work, ignore_errors=True)
    for why in bad[:40]:
        print('FAIL ' + why)
    print(f'arena_view_keep_matrix {"FAILED" if bad else "OK"}: {total} cells, {len(bad)} failures')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
