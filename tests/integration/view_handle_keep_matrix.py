#!/usr/bin/env python3
"""The `shared` handle a view operand was read through is kept until the
operation on the view is done, in a program the checker does not check
(#2982, manual 6.9.7 "Operands kept in compiled code").

A view retains nothing: `show(gx.items.view(), chg)` read the list of an
object that ended when `chg` gave `gx` another handle. The matrix:

  reach  where the handle lies: a global, a field of a global object (that
         is assigned, or whose object is replaced), an element of a list (that
         is assigned, or whose list is cleared), one that `get` or
         `get_unchecked` lends (#2549), a field of an element, an
         element of an array of fixed size and of a bounded vector, a field
         behind another handle (that is given another handle, or whose own
         handle is replaced), a `var` parameter, an element of a view
         parameter, and a handle to the list itself.
         Not here: a local whose handle is assigned while a view
         through it is in use is E0370 on every build
  view   what is a view of what: the list, a slice, a writable view, a view
         of an array of fixed size and of a bounded vector in the object, of
         a list in an element, the bytes of a long String and of one held in
         the object, a view a function makes, of numbers
  use    the operation: a call that runs what it is given, a later operand
         of a call, of a method, of a constructor, of a method of the view,
         the index of a subscript, the right side of an operator, an
         interpolation, a view handed on, the condition of an `if`, a `while`,
         the right side of `and`, a `return`, a `try` before and behind the
         view, a call in a `defer`, in a lambda, in a generic function

Every program replaces the handle while the view is in use, and prints what
the view was of before that. The object has a `drop` block that prints, so
the output says as well that it ends once, after the operation. Each program
is built with --no-borrow-check and run under valgrind: the expected output,
no error, nothing lost. (The checker rejects these with E0377, which
compile_fail/borrow/view_read_by_handle_repointed_*.iron hold.)

QUIET holds functions in which nothing can change a place while the view is
in use: their generated code retains no handle.

Usage: view_handle_keep_matrix.py IRONC [--jobs N] [--only TEXT] [--all]
                                  [--programs DIR] [--shard K/N]
  Without --all every reach and every use is drawn with the plain view and
  every view with the plain reach and use, plus a fortieth of the rest.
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

PRE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Part {
    var subs: [String]
    init(i: Int) { self.subs = [name(i), name(i + 1)] }
}
object Book {
    var n: Int
    var items: [String]
    var parts: [Part]
    var nums: [Int]
    var fixed: [Int; 4]
    var bvec: [String; <=4]
    var title: String
    var short: String
    init(i: Int) {
        self.n = i
        self.items = [name(i), name(i + 1), name(i + 2)]
        self.parts = [Part(i), Part(i + 1)]
        self.nums = [i, i + 1, i + 2]
        self.fixed = [i, i + 1, i + 2, i + 3]
        self.bvec = [name(i), name(i + 1)]
        self.title = name(i)
        self.short = "s{i}"
    }
    drop { println("end {self.n}") }
}
object Lib {
    var b: shared Book
    init(i: Int) { self.b = shared Book(i) }
}
object ListOf {
    var l: shared [String]
    init(i: Int) { self.l = shared [name(i), name(i + 1), name(i + 2)] }
}
'''

# reach: (globals, statements of main before, the handle, the replacement,
#         a wrapper of main's code, or None)
REACH = {
    'global': ('var g: shared Book = shared Book(1)', 'g', 'g = shared Book(50)'),
    'field': ('var lib: Lib = Lib(1)', 'lib.b', 'lib.b = shared Book(50)'),
    'whole': ('var lib: Lib = Lib(1)', 'lib.b', 'lib = Lib(50)'),
    'element': ('var bs: [shared Book] = [shared Book(1)]', 'bs[0]', 'bs[0] = shared Book(50)'),
    'cleared': ('var bs: [shared Book] = [shared Book(1)]', 'bs[0]', 'bs.clear()'),
    'got': ('var bs: [shared Book] = [shared Book(1)]', 'bs.get(0)', 'bs[0] = shared Book(50)'),
    'gotfast': ('var bs: [shared Book] = [shared Book(1)]', 'bs.get_unchecked(0)', 'bs.clear()'),
    'libs': ('var ls: [Lib] = [Lib(1)]', 'ls[0].b', 'ls[0] = Lib(50)'),
    'array': ('var ar: [shared Book; 2] = [shared Book(1), shared Book(2)]', 'ar[0]',
              'ar[0] = shared Book(50)'),
    'bounded': ('var bv: [shared Book; <=4] = [shared Book(1)]', 'bv[0]', 'bv.clear()'),
    'behind': ('var sl: shared Lib = shared Lib(1)', 'sl.b', 'sl.b = shared Book(50)'),
    'behindout': ('var sl: shared Lib = shared Lib(1)', 'sl.b', 'sl = shared Lib(50)'),
    'listof': ('var lo: ListOf = ListOf(1)', 'lo.l', 'lo.l = shared [name(50), name(51), name(52)]'),
    'varparam': ('var g: shared Book = shared Book(1)', 'p', 'g = shared Book(50)'),
    'viewparam': ('var bs: [shared Book] = [shared Book(1)]', 'vp[0]', 'bs[0] = shared Book(50)'),
}

# view: (the expression from handle H, the type, text of a read of v, what it prints)
VIEW = {
    'list': ('H.items.view()', 'View[String]', 'v[1].upper()', 'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'slice': ('H.items.view().slice(1, 2)', 'View[String]', 'v[0].upper()',
              'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'mut': ('H.items.view_mut()', 'ViewMut[String]', 'v[1].upper()', 'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'nested': ('H.parts[1].subs.view()', 'View[String]', 'v[0].upper()',
               'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'ofview': ('H.parts.view()[1].subs.view()', 'View[String]', 'v[0].upper()',
               'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'made': ('part(H.items.view())', 'View[String]', 'v[0].upper()', 'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'madelist': ('partl(H.items)', 'View[String]', 'v[0].upper()', 'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'bytes': ('H.title.bytes()', 'View[UInt8]', 'v[12]', '49'),
    'inbytes': ('H.short.bytes()', 'View[UInt8]', 'v[1]', '49'),
    'madebytes': ('tail(H.title)', 'View[UInt8]', 'v[0]', '49'),
    'fixed': ('H.fixed.view()', 'View[Int]', 'v[1]', '2'),
    'bvec': ('H.bvec.view()', 'View[String]', 'v[1].upper()', 'NAME NUMBER 2 LONG ENOUGH FOR THE HEAP'),
    'nums': ('H.nums.view()', 'View[Int]', 'v[1]', '2'),
}

# use: statements with V (the view), K (a function value that replaces the
# handle), N (a call that does and gives 1); `@` the text a read prints.
USE = {
    'given': ('show(V, K)', ['@']),
    'handed': ('outer(V, K)', ['@']),
    'value': ('val sh = [show]\nsh[0](V, K)', ['@']),
    'later': ('look(V, N)', ['@ 1']),
    'method': ('Shower().look(V, N)', ['@ 1']),
    'iface': ('var says: Says = Shower()\nsay(says, V, K)', ['@']),
    'made': ('val m = Made(V, N)\nprintln(m.text)', ['@']),
    'binop': ('println("{size(V) + size2(V2, N)}")', None),
    'interp': ('println("{text(V, N)} {N}")', ['@ 1']),
    'nest': ('look(V, plus(text(V2, N).len(), 0))', None),
    'ifc': ('if text(V, N) != "x" { println("yes") }', ['yes']),
    'while': ('var again = true\nwhile again and text(V, N) != "x" {\n    println("round")\n    again = false\n}',
              ['round']),
    'andr': ('val t = yes() and text(V, N) != "x"\nprintln("{t}")', ['true']),
    'andl': ('val t = text(V, N) != "x" and yes()\nprintln("{t}")', ['true']),
    'skipped': ('val t = no() and text(V, N) != "x"\nprintln("{t}")\nK()', ['false']),
    'ret': ('println(back(K))', ['@']),
    'tryafter': ('println("{tried(K, 1)}")', ['Ok']),
    'tryfails': ('println("{tried(K, 0)}")', ['Err']),
    'defer': ('deferred(K)', ['body', '@']),
    'lambda': ('val l = func() { show(V, K) }\nl()', ['@']),
    'generic': ('gen(V, K, 3)', ['@ 3']),
}

# uses of the view itself, for the views they fit: (view, statement, output)
OWN = {
    'index': ('list', 'println(V[N])', ['name number 2 long enough for the heap']),
    'indexmethod': ('list', 'println(V[N].upper())', ['NAME NUMBER 2 LONG ENOUGH FOR THE HEAP']),
    'indexgiven': ('list', 'shows(V[1], K)', ['name number 2 long enough for the heap']),
    'partgiven': ('list', 'shows(H.parts.view()[1].subs[0], K)', ['name number 2 long enough for the heap']),
    'numindex': ('nums', 'println("{V[N]}")', ['2']),
    'numplus': ('nums', 'println("{V[N] + N}")', ['3']),
    'slicelate': ('list', 'println("{V.slice(N, 3).len()}")', ['2']),
    'slicegiven': ('list', 'println(V.slice(N, 3)[0])', ['name number 2 long enough for the heap']),
    'tolist': ('nums', 'println("{V.slice(0, 1 + N).to_list().len()}")', ['2']),
    'starts': ('bytes', 'val t = V.starts_with(late("name", K))\nprintln("{t}")', ['true']),
    'equals': ('bytes', 'val t = V.equals(late("name", K))\nprintln("{t}")', ['false']),
    'tostring': ('bytes', 'println("{V.slice(0, 10 + N).to_string()}")', ['name number']),
}

FUNCS = '''func part(v: View[String]) -> View[String] { return v.slice(1, 3) }
func partl(xs: [String]) -> View[String] { return xs.view().slice(1, 3) }
func tail(s: String) -> View[UInt8] { return s.bytes().slice(12, 14) }
func show(v: VT, f: func() -> Void) {
    f()
    println("{READ}")
}
func shows(s: String, f: func() -> Void) {
    f()
    println(s)
}
func outer(v: VT, f: func() -> Void) { show(v, f) }
func look(v: VT, n: Int) { println("{READ} {n}") }
func text(v: VT, n: Int) -> String {
    if n > 5 { return "x" }
    return "{READ}"
}
func size(v: VT) -> Int { return v.len() }
func size2(v: VT, n: Int) -> Int { return v.len() + n }
func plus(a: Int, b: Int) -> Int { return a + b }
func yes() -> Bool { return true }
func no() -> Bool { return false }
func gen[T](v: VT, f: func() -> Void, x: T) {
    f()
    println("{READ} {x}")
}
func late(s: String, f: func() -> Void) -> View[UInt8] {
    f()
    return s.bytes()
}
interface Says {
    func say(v: VT, f: func() -> Void)
}
object Shower impl Says {
    init() { }
    func look(v: VT, n: Int) { println("{READ} {n}") }
    func say(v: VT, f: func() -> Void) {
        f()
        println("{READ}")
    }
}
object Quiet impl Says {
    init() { }
    func say(v: VT, f: func() -> Void) { println("quiet") }
}
func say(var s: Says, v: VT, f: func() -> Void) { s.say(v, f) }
object Made {
    var text: String
    init(v: VT, n: Int) { self.text = "{READ}" }
}
func may(k: Int) -> Result[Int, String] {
    if k == 0 { return Result.Err("no") }
    return Result.Ok(k)
}
'''


# (the body, how many handles its generated code retains: the copy a `val`
# makes, a parameter taken by value, the keep of a view operand)
QUIET = [
    ('return total(g.nums.view())', 0),
    ('return g.nums.view()[1]', 0),
    ('return g.nums.view().slice(0, 2).len() + g.items.view().len()', 0),
    ('return total(g.nums.view()) + total(lib.b.nums.view().slice(1, 2))', 0),
    ('if g.title.bytes().starts_with("name".bytes()) { return 1 }\n    return 0', 0),
    ('val h = g\n    return ran(h.nums.view(), chg)', 1),
    ('return ran(p.nums.view(), chg)', 1),
    ('return ran(g.nums.view(), chg)', 1),
    ('return totaln(g.nums.view(), chgn())', 1),
]


def quiet(ironc, work):
    d = os.path.join(work, 'quiet')
    os.makedirs(d)
    src = (PRE + 'var g: shared Book = shared Book(1)\nvar lib: Lib = Lib(1)\n'
           'func chg() { g = shared Book(50) }\n'
           'func chgn() -> Int {\n    g = shared Book(50)\n    return 1\n}\n'
           'func total(v: View[Int]) -> Int {\n    var t = 0\n'
           '    for i in range(v.len()) { t += v[i] }\n    return t\n}\n'
           'func totaln(v: View[Int], n: Int) -> Int { return total(v) + n }\n'
           'func ran(v: View[Int], f: func() -> Void) -> Int {\n    f()\n    return total(v)\n}\n')
    for i, (body, _) in enumerate(QUIET):
        src += f'func quiet_{i}({"p: shared Book" if "p." in body else ""}) -> Int {{\n    {body}\n}}\n'
    src += 'func main() {\n' + ''.join(f'    println("{{quiet_{i}({"g" if "p." in b else ""})}}")\n' for i, (b, _) in enumerate(QUIET)) + '}\n'
    with open(os.path.join(d, 'q.iron'), 'w') as f:
        f.write(src)
    b = subprocess.run([ironc, 'build', '--no-borrow-check', '--emit-c', 'q.iron', '-o', 'q'], cwd=d,
                       capture_output=True, text=True, timeout=300)
    made = [os.path.join(r, n) for r, _, ns in os.walk(d) for n in ns if n.endswith('.c')]
    if b.returncode or len(made) != 1:
        return ['quiet: does not build: ' + (b.stdout + b.stderr)[:600]]
    with open(made[0]) as f:
        text = f.read()
    bad = []
    for i, (body, kept) in enumerate(QUIET):
        m = re.search(r'^[^\n;]*\bIron_quiet_%d\([^\n;]*\{\n(.*?)^\}' % i, text, re.M | re.S)
        if not m:
            bad.append(f'quiet: no function for `{body}`')
            continue
        n = len(re.findall(r'^\s*iron_rc_retain\(\(void \*\)', m.group(1), re.M))
        if n != kept:
            bad.append(f'quiet: {n} handles retained, expected {kept}: `{body}`')
    return bad


def indent(text, by='    '):
    return ''.join(by + l + '\n' for l in text.split('\n'))


def program(reach, view, use):
    """The program of a cell and what it prints, or None where the cell
    does not exist."""
    top, handle, change = REACH[reach]
    if use in OWN:
        want_view, stmt, out = OWN[use]
        if view != want_view:
            return None
    else:
        stmt, out = USE[use]
    take, vt, read, prints = VIEW[view]
    if reach == 'listof':
        # the handle is the list: no object with a `drop` block
        if 'H.items' not in take or use == 'partgiven':
            return None
        take = take.replace('H.items', 'H')
    v = take.replace('H', handle)
    local = reach in ('viewparam', 'varparam')
    # a function of the program that is given nothing cannot name a local
    if local and use in ('ret', 'tryafter', 'tryfails', 'defer'):
        return None
    # a lambda bound to a name may not capture a list (E0328), a `var`
    # parameter or a view
    if use == 'lambda' and reach not in ('global', 'field', 'whole', 'behind', 'behindout'):
        return None
    if view == 'mut' and use in ('binop', 'nest'):
        return None
    src = PRE + FUNCS.replace('VT', vt).replace('READ', read)
    if top:
        src += top + '\n'
    src += f'func chg() {{\n    {change}\n}}\nfunc chgn() -> Int {{\n    {change}\n    return 1\n}}\n'
    src += (f'func back(f: func() -> Void) -> String {{\n    return kept({v}, f)\n}}\n'
            f'func kept(v: {vt}, f: func() -> Void) -> String {{\n    f()\n    return "{{{read}}}"\n}}\n'
            f'func looked(v: {vt}, n: Int, k: Int) -> Int {{\n    return k\n}}\n'
            f'func ran(f: func() -> Void) -> Int {{\n    f()\n    return 1\n}}\n'
            f'func trying(f: func() -> Void, k: Int) -> Result[Int, String] {{\n'
            f'    return Result.Ok(looked({v}, ran(f), try may(k)))\n}}\n'
            f'func tried(f: func() -> Void, k: Int) -> String {{\n    match trying(f, k) {{\n'
            f'        Result.Ok(_) -> return "Ok"\n        Result.Err(_) -> return "Err"\n    }}\n}}\n'
            f'func deferred(f: func() -> Void) {{\n    defer {{\n        show({v}, f)\n    }}\n'
            f'    println("body")\n}}\n') if not local else ''
    body = (stmt.replace('V2', '\x01').replace('V', '\x02').replace('K', '\x03')
            .replace('N', '\x04').replace('H', handle))
    body = body.replace('\x01', v).replace('\x02', v).replace('\x03', 'chg').replace('\x04', 'chgn()')
    if reach == 'varparam':
        src += f'func inner(var p: shared Book) {{\n{indent(body)}}}\n'
        body = 'inner(g)'
    if reach == 'viewparam':
        src += f'func inner(vp: View[shared Book]) {{\n{indent(body)}}}\n'
        body = 'inner(bs.view())'
    src += 'func main() {\n' + indent(body) + '    println("after")\n}\n'
    want = [l.replace('@', prints) for l in out] if out is not None else None
    return src, want


def cells(everything, only):
    uses = list(USE) + list(OWN)
    for reach in REACH:
        for view in VIEW:
            for use in uses:
                cell = f'{reach}-{view}-{use}'
                if only and only not in cell:
                    continue
                plain = (reach == 'global') + (view == 'list') + (use == 'given')
                if use in OWN:
                    plain = (reach == 'global') + (view == OWN[use][0]) + 1
                if not everything and not only and plain < 2 and zlib.crc32(cell.encode()) % 40:
                    continue
                made = program(reach, view, use)
                if made:
                    yield cell, made


def run(ironc, work, cell, made):
    src, want = made
    d = os.path.join(work, cell)
    os.makedirs(d)
    with open(os.path.join(d, 'm.iron'), 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', '--no-borrow-check', 'm.iron', '-o', 'm'], cwd=d,
                           capture_output=True, text=True, timeout=300)
        if b.returncode:
            return cell, 'does not build: ' + (b.stdout + b.stderr)[:600]
        v = subprocess.run(['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite',
                            '--error-exitcode=77', './m'], cwd=d, capture_output=True, text=True,
                           timeout=300)
    except subprocess.TimeoutExpired:
        return cell, 'timed out'
    if v.returncode or v.stderr.strip():
        return cell, f'exit {v.returncode}: ' + v.stderr[:600]
    lines = v.stdout.split('\n')[:-1]
    if cell.startswith('listof-'):
        pass
    elif lines.count('end 1') != 1:
        return cell, f'the object ended {lines.count("end 1")} times: {lines}'
    if want is not None:
        got = [l for l in lines if not l.startswith('end ')]
        if got != want + ['after']:
            return cell, f'printed {got}, expected {want + ["after"]}'
        # the object ends after the last line that reads it
        last = max(i for i, l in enumerate(lines) if l == want[-1])
        if not cell.startswith('listof-') and want[-1] not in ('false', 'Err', 'Ok') and cell.split('-')[2] in (
                'given', 'handed', 'later', 'method', 'iface', 'generic', 'indexgiven', 'partgiven') \
                and lines.index('end 1') < last:
            return cell, f'the object ended before it was read: {lines}'
    shutil.rmtree(d, ignore_errors=True)
    return cell, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--programs')
    ap.add_argument('--shard', default='0/1', help='K/N: every N-th program from the K-th on')
    a = ap.parse_args()
    if a.programs:
        os.makedirs(a.programs, exist_ok=True)
        for cell, (src, _) in cells(a.all, a.only):
            with open(os.path.join(a.programs, cell + '.iron'), 'w') as f:
                f.write(src)
        return 0
    if not shutil.which('valgrind'):
        print('view_handle_keep_matrix SKIPPED (no valgrind)')
        return 0
    ironc = os.path.abspath(a.ironc)
    work = tempfile.mkdtemp(prefix='view_handle_keep_')
    bad = total = 0
    try:
        if not a.only and a.shard.startswith('0/'):
            for why in quiet(ironc, work):
                bad += 1
                print(f'FAIL {why}', flush=True)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            k, n = map(int, a.shard.split('/'))
            jobs = [ex.submit(run, ironc, work, c, m)
                    for i, (c, m) in enumerate(cells(a.all, a.only)) if i % n == k]
            for j in concurrent.futures.as_completed(jobs):
                cell, why = j.result()
                total += 1
                if why:
                    bad += 1
                    print(f'FAIL {cell}: {why}', flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if bad or not total:
        print(f'view_handle_keep_matrix FAILED ({bad} of {total})')
        return 1
    print(f'view_handle_keep_matrix OK ({total} programs)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
