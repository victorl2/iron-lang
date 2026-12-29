#!/usr/bin/env python3
"""`"{a}"` where `a` is the optional of an object with to_string() (#3686).

The text of a `T?` is what `T.to_string()` returns, or "null". So a rule that
follows calls must read `"{a}"` for a `T?` as it reads it for a `T`: each
program is written with both and checked in the three modes, and the two must
get the same answer, which for the rules below is also written here (a matrix
in which nothing is refused proves nothing).

  place   where the value lies: a local, a parameter, a global, a field, an
          element, a tuple part, a call, a loop variable, a captured value, a
          `shared` handle, the upgrade of a `weak` one, an optional after its
          null check, ...
  rule    what to_string() does beside the code around the interpolation: it
          replaces a list that a view, a loop or an operand reads, directly or
          in a function that is called; it reads an object a task writes

The programs that are accepted are built and run: the same text, and "null"
for no value, with to_string() run once for each value that is there.

Usage: optional_text_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--keep DIR] [--expect-broken]
--expect-broken: for a compiler without the fix; fails if every program does
what it should.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

MODES = ('off', 'on', 'strict')

# place: (declarations, statements of main before, the expression, what is
# around the use). T is the type, `T` or `T?`; MAKE a new T; USE the statement
# with the interpolation of EXPR and what is beside it.
PLACES = {
    'val': ('', 'val a: TYPE = MAKE', 'a', 'USE'),
    'var': ('', 'var a: TYPE = MAKE\n    a = MAKE', 'a', 'USE'),
    'global_val': ('val a: TYPE = made()\n', '', 'a', 'USE'),
    'global_var': ('var a: TYPE = made()\n', '', 'a', 'USE'),
    'field': ('object H {\n    val p: TYPE\n}\n', 'val h = H(MAKE)', 'h.p', 'USE'),
    'shared_field': ('object H {\n    val p: TYPE\n}\n', 'val h = shared H(MAKE)', 'h.p', 'USE'),
    'nested_field': ('object H {\n    val p: TYPE\n}\nobject G {\n    val h: H\n}\n',
                     'val g = G(H(MAKE))', 'g.h.p', 'USE'),
    'element': ('', 'val xs: [TYPE] = [MAKE]', 'xs[0]', 'USE'),
    'got': ('', 'val xs: [TYPE] = [MAKE]', 'xs.get(0)', 'USE'),
    'mapped': ('', 'var m: Map[Int, TYPE] = Map()\n    m.put(1, MAKE)', 'm.get(1)', 'USE'),
    'array': ('', 'val xs: [TYPE; 2] = [MAKE, MAKE]', 'xs[1]', 'USE'),
    'tuple': ('func pair() -> (TYPE, Int) { return (MAKE, 1) }\n', 'val (a, k) = pair()', 'a', 'USE'),
    'call': ('func find(k: Int) -> TYPE { return MAKE }\n', '', 'find(1)', 'USE'),
    'method': ('object H {\n    val p: TYPE\n    readonly func give() -> TYPE { return self.p }\n}\n',
               'val h = H(MAKE)', 'h.give()', 'USE'),
    'generic': ('func same[X](x: X) -> X { return x }\n', 'val a: TYPE = MAKE', 'same(a)', 'USE'),
    'generic_object': ('object Keep[X] {\n    val x: X\n}\n', 'val b = Keep[TYPE](MAKE)', 'b.x', 'USE'),
    'loop': ('', 'val ts: [TYPE] = [MAKE]', 't', 'for t in ts {\n        USE\n    }'),
    'lambda': ('func run(f: func() -> Void) { f() }\n', 'val a: TYPE = MAKE', 'a',
               'run(func() {\n        USE\n    })'),
    'nested_lambda': ('func run(f: func() -> Void) { f() }\n', 'val a: TYPE = MAKE', 'a',
                      'run(func() {\n        run(func() {\n        USE\n        })\n    })'),
    'deferred': ('func run(f: func() -> Void) { f() }\n', 'val a: TYPE = MAKE', 'a',
                 'defer run(func() {\n        USE\n    })'),
    'handle': ('', 'val a: HANDLE = shared MAKE', 'a', 'USE'),
    'weak': ('', 'val s = shared MAKE\n    val w = s.weak()', 'UPGRADED', 'USE'),
    'checked': ('', 'val a: TYPE = MAKE', 'a', 'CHECKED'),
    'payload': ('enum E {\n    A(TYPE),\n    B\n}\n', 'val e = E.A(MAKE)', 'p',
                'match e {\n        E.A(p) -> {\n        USE\n        }\n        E.B -> {}\n    }'),
    'within': ('func text(s: String) -> String { return s }\n', 'val a: TYPE = MAKE', 'text("<{a}>")', 'USE'),
    'in_text': ('', 'val a: TYPE = MAKE', '("<" + "{a}")', 'USE'),
    'self_field': ('object H {\n    val p: TYPE\n    func show() {\n        USE\n    }\n}\n',
                   'var h = H(MAKE)', 'self.p', 'h.show()'),
    'parameter': ('func show(p: TYPE) {\n    USE\n}\n', '', 'p', 'show(MAKE)'),
    'var_parameter': ('func show(var p: TYPE) {\n    USE\n    p = MAKE\n}\n',
                      'var a: TYPE = MAKE', 'p', 'show(a)'),
}
# The value is a `T` in both programs of these: what changes is how it is read.
PLAIN = {'UPGRADED': ('s', 'w.shared()'),
         'HANDLE': ('shared T', 'shared T?'),
         'CHECKED': ('USE', 'if a != null {\n        USE\n    }')}

NAMES = ('var names: [String] = [name(1), name(2)]\n'
         'func clear_all() { names = [name(7)] }\n')
CELL = 'object Cell {\n    var v: Int\n    init() { self.v = 0 }\n}\nval cell = shared Cell()\n'
# rule: (declarations, fields of T, their values, what to_string() does, the
# use, the errors by mode; None where only T and T? are compared)
RULES = {
    'plain': (NAMES, '', '', '', 'println("{EXPR}")', ('', '', '')),
    'view': (NAMES, '', '', 'clear_all()',
             'val v = names.view()\n    println("{EXPR}")\n    println("<{v[0]}>")',
             ('E0377', 'E0377', 'E0377')),
    'loop': (NAMES, '', '', 'clear_all()',
             'for each in names {\n        println("{EXPR}")\n        println(each)\n    }',
             ('', 'E0377', 'E0377')),
    'operand': (NAMES + 'func both(xs: [String], s: String) { println("{s} {xs[0]}") }\n', '', '',
                'clear_all()', 'both(names, "{EXPR}")', None),
    'element': (NAMES + 'func both(x: String, s: String) { println("{s} {x}") }\n', '', '',
                'clear_all()', 'both(names[0], "{EXPR}")', None),
    'same_text': (NAMES, '', '', 'clear_all()', 'println("{names[0]} {EXPR}")', None),
    'push': (NAMES, '', '', 'clear_all()',
             'val v = names.view()\n    var out = ""\n    out += "{EXPR}"\n    println("<{v[0]}{out}>")',
             ('E0377', 'E0377', 'E0377')),
    'reads': (CELL, '', '', 'if cell.v < 0 { return "negative" }',
              'val task = spawn("t") {\n        for k in range(9) { cell.v += 1 }\n        return 0\n    }\n'
              '    println("{EXPR}")\n    val r = await task', (None, 'E0380', 'E0380')),
}
# Rules on whole functions, written out: the answer for T and for T? is the same.
WHOLE = {
    'callee_view': (NAMES + 'func show(a: TYPE) { println("{a}") }\n', 'clear_all()',
                    'val v = names.view()\n    show(T())\n    println("<{v[0]}>")', 'E0377'),
    'returned_view': (NAMES + 'func text(a: TYPE) -> String { return "{a}" }\n', 'clear_all()',
                      'val v = names.view()\n    val s = text(T())\n    println("<{v[0]}{s}>")', 'E0377'),
    'global_read': (CELL, 'if cell.v < 0 { return "negative" }',
                    'val a: TYPE = T()\n    val task = spawn("t") {\n        println("{a}")\n        return 0\n    }\n'
                    '    cell.v += 1\n    val r = await task', (None, 'E0380', 'E0380')),
}
# Written out in full: what to_string() reaches is in the object. The last
# value is whether the program is run.
HELD = ('object Cell {\n    var v: Int\n    init() { self.v = 0 }\n}\n'
        'object T {\n    val c: shared Cell\n    readonly func to_string() -> String {\n        BODY\n    }\n}\n'
        'func pass_on[Y](y: Y) -> Y { return y }\n')
READS = HELD.replace('BODY', 'return "{self.c.v}"')
STARTS = 'val out: Channel[Int] = Channel[Int](64)\n' + HELD.replace(
    'BODY', 'val c = self.c\n        spawn("t") {\n            out.send(c.v)\n            return 0\n        }\n'
    '        return "x"')
START = 'func main() {\n    val one = pass_on(1)\n    val cell = shared Cell()\n    val a: TYPE = T(cell)\n'
MOVED = ('nocopy object T {\n    var s: String\n    init(k: Int) { self.s = "text {k} long enough to be on the heap" }\n'
         '    drop { println("drop {self.s}") }\n    readonly func to_string() -> String { return "T:" + self.s }\n}\n'
         'func main() {\n    var a: TYPE = T(1)\n    println("<{a.take()}>")\n    println("end")\n}\n')
FULL = {
    'task_shows': (READS + START + '    val task = spawn("t") {\n        println("{a}")\n        return 0\n    }\n'
                   '    cell.v += 1\n    val r = await task\n}\n', (None, 'E0379', 'E0379'), False),
    'task_showed': (READS + START + '    val task = spawn("t") {\n        println("{a}")\n        return 0\n    }\n'
                    '    val r = await task\n    cell.v += 1\n    println("{a}")\n}\n', '', True),
    'task_writes': (READS + START + '    val task = spawn("t") {\n        cell.v += 1\n        return 0\n    }\n'
                    '    println("{a}")\n    val r = await task\n}\n', (None, 'E0379', 'E0379'), False),
    # A function that leaves a task running is a `spawn` for its caller
    # since #2555: refused for both, or for neither.
    'task_starts': (STARTS + START + '    println("{a}")\n    cell.v += 1\n}\n', None, False),
    # The value that is moved out for the text: it was read from the variable
    # after take() had emptied it.
    'moved': (MOVED, '', True),
    # What a `pure` method and a `threadsafe` function value may call.
    'pure': ('object T {\n    val n: Int\n    readonly func to_string() -> String { return "{self.n}" }\n}\n'
             'object H {\n    val a: TYPE\n    pure func text() -> String { return "{self.a}" }\n}\n'
             'func main() { println(H(T(1)).text()) }\n', None, False),
    'threadsafe': (CELL + 'object T {\n    readonly func to_string() -> String { return "{cell.v}" }\n}\n'
                   'func main() {\n    val a: TYPE = T()\n'
                   '    val f: threadsafe func() -> String = func() -> String { return "{a}" }\n'
                   '    cell.v += 1\n    println(f())\n}\n', (None, 'E0380', 'E0380'), False),
}
HEAD = ('func name(i: Int) -> String { return "built {i} string long enough to be on the heap" }\n'
        # Bodies are checked a second time in a program that instantiates one.
        'func pass_on[Y](y: Y) -> Y { return y }\n')


def object_t(does):
    return ('object T {\n    var s: String\n    init() { self.s = name(5) }\n'
            '    readonly func to_string() -> String {\n        %s\n        return "T:" + self.s\n    }\n}\n'
            'func made() -> TYPE { return T() }\n' % (does or 'val n = 1'))


def finish(src, optional):
    for word, (plain, opt) in PLAIN.items():
        src = src.replace(word, opt if optional else plain)
    return src


def program(place, rule, optional):
    decl, setup, expr, around = PLACES[place]
    rdecl, _, _, does, use, _ = RULES[rule]
    src = (HEAD + rdecl + object_t(does) + decl + 'func main() {\n    val one = pass_on(1)\n    ' + setup + '\n    ' +
           around + '\n}\n')
    src = finish(src, optional).replace('USE', use).replace('EXPR', expr)
    return finish(src, optional).replace('MAKE', 'T()').replace('TYPE', 'T?' if optional else 'T')


def whole(name, optional):
    decl, does, body, _ = WHOLE[name]
    src = HEAD + decl + object_t(does) + 'func main() {\n    val one = pass_on(1)\n    ' + body + '\n}\n'
    return src.replace('TYPE', 'T?' if optional else 'T')


# What has no value: the text is "null" and to_string() does not run.
NULLS = '''var ran = 0
object T {
    var s: String
    init(k: Int) { self.s = "text {k} long enough to be on the heap" }
    readonly func to_string() -> String {
        ran += 1
        return "T:" + self.s
    }
}
object H {
    val p: T?
}
nocopy object M {
    var s: String
    init() { self.s = "moved out of a field, long enough to be on the heap" }
    readonly func to_string() -> String { return self.s }
}
object G {
    var m: M?
    init() { self.m = M() }
}
var asked = 0
func same[X](x: X) -> X { return x }
func find(k: Int) -> T? {
    asked += 1
    if k > 0 { return T(k) }
    return null
}
func show(p: T?) -> String { return "{p}" }
func main() {
    val none: T? = null
    val some: T? = T(1)
    val xs: [T?] = [find(2), null]
    val h = H(null)
    val s: shared T? = shared T(3)
    var gone: shared T? = null
    println("{none} {some} {xs[0]} {xs[1]} {h.p} {s} {gone} {same(none)}")
    println("{find(4)} {find(0)} {show(null)} {show(T(5))} {"{none}"}")
    println("{ran} {asked}")
    var g = G()
    println("{g.m.take()} {g.m} {g.m.take()}")
}
'''
NULLS_TEXT = ('null T:text 1 long enough to be on the heap T:text 2 long enough to be on the heap null null '
              'T:text 3 long enough to be on the heap null null\n'
              'T:text 4 long enough to be on the heap null null T:text 5 long enough to be on the heap null\n'
              '5 3\nmoved out of a field, long enough to be on the heap null null\n')


def run(cmd, timeout=300):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
        return p.returncode, p.stdout.decode('utf-8', 'replace')
    except subprocess.TimeoutExpired:
        return -1, 'no answer in %d s' % timeout


def codes(ironc, path, mode):
    cmd = [ironc, 'check'] + ([] if mode == 'off' else ['--borrow-check=' + mode]) + [path]
    rc, out = run(cmd)
    found = ' '.join(sorted(set(re.findall(r'error\[(E\d+)\]', out))))
    if rc not in (0, 1) or (rc == 1) != bool(found):
        return 'exit %d: %s' % (rc, out[-300:])
    return found


def built(ironc, path, valgrind):
    exe = path[:-5]
    rc, out = run([ironc, 'build', path, '-o', exe])
    if rc != 0:
        return 'build: ' + out[-300:]
    cmd = [exe]
    if valgrind:
        cmd = [valgrind, '-q', '--error-exitcode=77', '--leak-check=full', exe]
    rc, out = run(cmd)
    return '%d\n%s' % (rc, out)


def cell(ironc, tmp, name, sources, want, runs, valgrind):
    """The failures of one pair of programs."""
    bad, paths = [], []
    for kind, src in zip(('plain', 'optional'), sources):
        path = os.path.join(tmp, '%s_%s.iron' % (name, kind))
        with open(path, 'w') as f:
            f.write(src)
        paths.append(path)
    for i, mode in enumerate(MODES):
        plain, opt = (codes(ironc, p, mode) for p in paths)
        if plain != opt:
            bad.append('%s, %s: T gives [%s], T? gives [%s]' % (name, mode, plain, opt))
        expected = want[i] if isinstance(want, tuple) else want
        if expected is not None and plain != expected:
            bad.append('%s, %s: T gives [%s], expected [%s]' % (name, mode, plain, expected))
    if runs and not bad:
        plain, opt = (built(ironc, p, valgrind) for p in paths)
        if plain != opt or not plain.startswith('0\n'):
            bad.append('%s: T runs as %r, T? as %r' % (name, plain, opt))
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--expect-broken', action='store_true')
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    valgrind = shutil.which('valgrind')
    tmp = args.keep or tempfile.mkdtemp(prefix='optional_text_')
    os.makedirs(tmp, exist_ok=True)
    work = []
    for place in PLACES:
        for rule in RULES:
            want = RULES[rule][5]
            work.append(('%s_%s' % (place, rule), [program(place, rule, o) for o in (False, True)], want,
                         rule == 'plain'))
    for name in WHOLE:
        work.append((name, [whole(name, o) for o in (False, True)], WHOLE[name][3], False))
    for name, (src, want, runs) in FULL.items():
        work.append((name, [src.replace('TYPE', t) for t in ('T', 'T?')], want, runs))
    work = [w for w in work if args.only in w[0]]
    bad = []
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for r in pool.map(lambda w: cell(ironc, tmp, *w, valgrind), work):
                bad += r
        if args.only in 'nulls':
            path = os.path.join(tmp, 'nulls.iron')
            with open(path, 'w') as f:
                f.write(NULLS)
            got = built(ironc, path, valgrind)
            if got != '0\n' + NULLS_TEXT:
                bad.append('nulls: %r' % got)
    finally:
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    for b in bad:
        print(b)
    print('%d pairs of programs, %d answers wrong' % (len(work), len(bad)))
    if args.expect_broken:
        print('optional_text_matrix ' + ('BROKEN AS EXPECTED' if bad else 'FAILED: nothing is wrong'))
        return 0 if bad else 1
    print('optional_text_matrix ' + ('FAILED' if bad else 'OK'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
