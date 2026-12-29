#!/usr/bin/env python3
"""A value lent to a call beside a writable view of the list it lies in (#2426).

An operand read from an element of a list is in use for the whole call. A
writable view of the list is a second way to that element: given to the
callee beside the operand, captured by a lambda that is given beside it, or
written through by a later operand of the same call. A build without the checker keeps
the operand as it keeps one read from a global (a String, a handle and an
interface value are held, a list, a map and what a value owns are pinned),
and the checker rejects the call where it runs (E0377).

This writes one program for every combination of

  value   what is lent (VALUES below): a String, a list, an interface
          value, a map, an optional list, an object that owns a list, an
          object that owns a Box, the whole element (which owns a list,
          a map and an interface value)
  place   where the list lives (PLACES below): a local list, a local array
          of fixed size, a field of a local object, the variable of a `for`
          loop over a local list, a global list (the reference: it is kept
          whatever the operands are)
  way     how the view reaches the code that writes (WAYS below): given
          beside the value to a function, to a method reached through an
          interface, to a function value, to a lambda bound to a `val`; a slice of it; made in the call;
          captured by a lambda given beside the value; written through by a
          later operand, directly or in a lambda; and three shapes that
          free nothing the callee still reads (the callee only reads the
          view, it writes when it is done reading, the view is of another
          list)
  change  what is written through the view: the element, or the part that
          was lent

and holds each to this:

  - built without the checker it makes no memory error: it runs to its end
    or is stopped by the pin of what the value owns;
  - one that runs to its end prints what the operand held when it was
    read, not what the write put there;
  - where the write comes before the callee's read, `--borrow-check=on`
    rejects it (E0377), except for the cells of GAPS, which name their
    issue;
  - a shape that frees nothing the callee reads (`quiet`, `other`) is
    accepted in the three modes and runs to its end.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unkept] [--dump FILE]

--dump FILE writes one line for each program: its name, the verdict of the
three modes, what the unchecked build does and whether it printed the value
the operand held (to compare two compilers).

--stride N takes every Nth program (the test suite runs a part; the whole
matrix is run by hand when the keep of an operand is changed).

--expect-unkept is for a compiler from before the change: the cells that
read freed memory are counted and are no failures (the evidence of what
the change closed).
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    readonly func label() -> String { return self.tag }
}
object Crate {
    var items: [String]
    var tag: String
    init(i: Int) {
        self.items = [name(i + 50), name(i + 60)]
        self.tag = name(i + 70)
    }
}
object Boxed {
    var n: Int
    var cell: Box[Int]
    init(i: Int) {
        self.n = i
        self.cell = Box[Int](i + 80)
    }
}
//iron:noborrow
func peek(b: Boxed) -> String { return "{b.cell.unwrap()}{b.n}" }
object Holder {
    var shape: Shape
    var note: String
    var items: [String]
    var table: Map[String, String]
    var maybe: [String]?
    var crate: Crate@BOXFIELD@
    init(i: Int) {
        self.shape = Circle(name(i))
        self.note = name(i + 10)
        self.items = [name(i + 20), name(i + 30)]
        self.table = Map[String, String]()
        self.table.put("k", name(i + 40))
        self.maybe = [name(i + 90)]
        self.crate = Crate(i)@BOXINIT@
    }
}
object Own {
    var xs: [Holder]
    init() { self.xs = [Holder(1), Holder(2)] }
}
var gxs: [Holder] = [Holder(1), Holder(2)]
func run(f: func() -> Void) { f() }
func runs(f: func() -> Void) -> String {
    f()
    return name(8)
}
'''

# value: (its type; the part of the element, '' for the whole; how the
#         callee reads `p`, a String; the write of that part through `m`;
#         what the read gives for element 1 as it was made)
def nm(i):
    return 'name number %d long enough for the heap' % i


VALUES = {
    'string': ('String', '.note', 'p', 'm[0].note = name(7)', nm(11)),
    'list': ('[String]', '.items', 'p[0] + p[1]', 'm[0].items = [name(7), name(7)]',
             nm(21) + nm(31)),
    'interface': ('Shape', '.shape', 'p.label()', 'm[0].shape = Circle(name(7))', nm(1)),
    'map': ('Map[String, String]', '.table', 'p.get_or("k", "none")',
            'm[0].table = Map[String, String]()', nm(41)),
    'optional': ('[String]?', '.maybe', 'opt(p)', 'm[0].maybe = [name(7)]', nm(91)),
    'crate': ('Crate', '.crate', 'p.items[0] + p.tag', 'm[0].crate = Crate(7)', nm(51) + nm(71)),
    'boxed': ('Boxed', '.boxed', 'peek(p)', 'm[0].boxed = Boxed(7)',
              '811'),
    'whole': ('Holder', '', 'p.items[0] + p.note + p.shape.label()', 'm[0].note = name(7)\n'
              '    m[0].items = [name(7), name(7)]\n    m[0].shape = Circle(name(7))',
              nm(21) + nm(11) + nm(1)),
}

# place: (statements of main before the call; the list; the element)
PLACES = {
    'local': ('var xs = [Holder(1), Holder(2)]', 'xs', 'xs[0]'),
    'fixed': ('var xs: [Holder; 2] = [Holder(1), Holder(2)]', 'xs', 'xs[0]'),
    'field': ('var own = Own()', 'own.xs', 'own.xs[0]'),
    'for': ('var xs = [Holder(1), Holder(2)]', 'xs', 'h'),
    'global': ('', 'gxs', 'gxs[0]'),
}

# way: (declarations, with @T@ the type of the value, @READ@ the callee's
#       read and @W@ the write through `m`; the call, with @E@ the operand
#       and @L@ the list; the write comes before the read; it frees nothing
#       the callee reads)
USE = ('func use(p: @T@, m: ViewMut[Holder]) {\n    @W@\n    println(@READ@)\n}\n')
SHOW = ('func show(p: @T@, t: String) { println(@READ@) }\n'
        'func repl(m: ViewMut[Holder]) -> String {\n    @W@\n    return name(8)\n}\n')
WAYS = {
    'beside': (USE, 'val v = @L@.view_mut()\n    use(@E@, v)', True, False),
    'beside_made': (USE, 'use(@E@, @L@.view_mut())', True, False),
    'beside_slice': (USE, 'val v = @L@.view_mut()\n    use(@E@, v.slice(0, 2))', True, False),
    'beside_interface': ('interface User { func use(p: @T@, m: ViewMut[Holder]) -> Void }\n'
                         'object U impl User {\n    var k: Int\n    init() { self.k = 0 }\n'
                         '    func use(p: @T@, m: ViewMut[Holder]) -> Void {\n    @W@\n'
                         '    self.k += 1\n    println(@READ@)\n    }\n}\n',
                         'var u: User = U()\n    val v = @L@.view_mut()\n    u.use(@E@, v)',
                         True, False),
    'beside_function': (USE, 'val f = use\n    val v = @L@.view_mut()\n    f(@E@, v)',
                        True, False),
    # A lambda bound to a `val` and called by that name is not read with
    # its arguments in the place of its parameters (#2775).
    'beside_lambda_val': ('', 'val f = func(p: @T@, m: ViewMut[Holder]) {\n    @W@\n'
                              '    println(@READ@)\n    }\n'
                              '    val v = @L@.view_mut()\n    f(@E@, v)', True, False),
    'beside_lambda': ('func usef(p: @T@, f: func() -> Void) {\n    f()\n    println(@READ@)\n}\n',
                      'val m = @L@.view_mut()\n    usef(@E@, func() {\n    @W@\n    })',
                      True, False),
    'beside_lambda_run': ('func usef(p: @T@, f: func() -> Void) {\n    run(f)\n'
                          '    println(@READ@)\n}\n',
                          'val m = @L@.view_mut()\n    usef(@E@, func() {\n    @W@\n    })',
                          True, False),
    'later': (SHOW, 'val v = @L@.view_mut()\n    show(@E@, repl(v))', True, False),
    'later_made': (SHOW, 'show(@E@, repl(@L@.view_mut()))', True, False),
    'later_lambda': ('func show(p: @T@, t: String) { println(@READ@) }\n',
                     'val m = @L@.view_mut()\n    show(@E@, runs(func() {\n    @W@\n    }))',
                     True, False),
    # The callee writes when it is done reading: nothing it reads is freed.
    # The checker rejects the call all the same, and the pin of a list the
    # value owns stops the write, as for a value read from a global.
    'late_write': ('func use(p: @T@, m: ViewMut[Holder]) {\n    println(@READ@)\n    @W@\n}\n',
                   'val v = @L@.view_mut()\n    use(@E@, v)', False, False),
    # The callee only reads the view.
    'quiet': ('func use(p: @T@, m: ViewMut[Holder]) {\n    println(@READ@)\n'
              '    println(m[1].note)\n}\n',
              'val v = @L@.view_mut()\n    use(@E@, v)', False, True),
    # The view is of another list.
    'other': (USE, 'var zs = [Holder(5), Holder(6)]\n    val v = zs.view_mut()\n    use(@E@, v)',
              False, True),
}

CHANGES = ('element', 'part')

# Cells that are accepted by the checker where the write comes before the
# read, or that read freed memory in a build without the checker, with the issue that
# holds them. A key is the parts of the name a cell must have.
GAPS = {
    # The checker does not place what a lambda called by the name of its
    # `val` writes through its parameter. A build without the checker keeps the value.
    # (Under a `for` loop over the list the rule of the loops rejects it.
    # With a view of a global the write is placed since #2734: the view
    # parameter of the lambda is read as the view the call gives it.)
    'beside_lambda_val-local': '#2775',
    'beside_lambda_val-fixed': '#2775',
    'beside_lambda_val-field': '#2775',
}


def gap_of(name):
    parts = name.split('-')
    for key, issue in GAPS.items():
        if all(part in parts for part in key.split('-')):
            return issue
    return None


def programs():
    out = []
    for vname, (vtype, part, read, wpart, was) in VALUES.items():
        for pname, (setup, lst, elem) in PLACES.items():
            for wname, (decls, call, before, harmless) in WAYS.items():
                for change in CHANGES:
                    write = 'm[0] = Holder(7)' if change == 'element' else wpart
                    body = call.replace('@E@', elem + part).replace('@L@', lst)
                    if pname == 'for':
                        body = body.replace('\n    ', '\n        ')
                        body = 'for h in xs {\n        ' + body + '\n        break\n    }'
                    text = PRELUDE
                    text += ('func opt(p: [String]?) -> String {\n'
                             '    if p != null { return p[0] }\n    return "none"\n}\n')
                    text += decls
                    text += 'func main() {\n    ' + (setup + '\n    ' if setup else '') + body + '\n}\n'
                    # Only the element of the cells that lend the Box has one:
                    # an object that holds a Box beside an interface value is
                    # borrowed where it lies (#2420), which is not asked here.
                    boxed = vname == 'boxed'
                    text = text.replace('@BOXFIELD@', '\n    var boxed: Boxed' if boxed else '')
                    text = text.replace('@BOXINIT@',
                                        '\n        self.boxed = Boxed(i)' if boxed else '')
                    text = (text.replace('@T@', vtype).replace('@READ@', read)
                            .replace('@W@', write))
                    name = '%s-%s-%s-%s' % (vname, pname, wname, change)
                    out.append((name, text, before, harmless, was))
    return out


def run(cmd, timeout=300):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return -9, '', 'TIMEOUT'


def codes(out):
    return sorted(set(re.findall(r'\bE\d{4}\b', out)))


def one(ironc, work, prog):
    name, text, before, harmless, was = prog
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    res = {'name': name, 'before': before, 'harmless': harmless}
    for mode in ('default', 'on', 'strict'):
        cmd = [ironc, 'check', '--borrow-check=off'] + ([] if mode == 'default' else ['--borrow-check=' + mode]) + [path]
        rc, out, err = run(cmd)
        res[mode] = (rc, codes(out + err))
    res['memory'], res['kept'] = None, None
    if res['default'][0] != 0:
        return res
    exe = os.path.join(work, name + '.bin')
    brc, _, berr = run([ironc, 'build', '--borrow-check=off', path, '-o', exe], 600)
    if brc != 0:
        res['memory'] = 'no build'
        return res
    vrc, vout, verr = run(['valgrind', '-q', '--error-exitcode=97', '--leak-check=no', exe], 600)
    if 'Invalid read' in verr or 'Invalid write' in verr or 'Invalid free' in verr:
        res['memory'] = 'invalid'
    elif vrc != 0:
        res['memory'] = 'stopped' if 'in use' in verr or 'lent by value' in verr else 'failed'
    else:
        res['memory'] = 'clean'
        lines = vout.splitlines()
        res['kept'] = bool(lines) and lines[0] == was
    try:
        os.remove(exe)
    except OSError:
        pass
    return res


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only = 4, 1, None
    for i, a in enumerate(args):
        if a == '-j':
            jobs = int(args[i + 1])
        if a == '--stride':
            stride = int(args[i + 1])
        if a == '--only':
            only = args[i + 1]
    unkept = '--expect-unkept' in args
    progs = programs()
    if '--list' in args:
        for p in progs:
            print(p[0])
        return 0
    if run(['valgrind', '--version'])[0] != 0:
        print('operand_beside_view_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    chosen = [p for i, p in enumerate(progs)
              if (not only or only in p[0]) and i % stride == 0]
    with ThreadPoolExecutor(jobs) as ex:
        results = list(ex.map(lambda p: one(ironc, work, p), chosen))
    for i, a in enumerate(args):
        if a == '--dump':
            with open(args[i + 1], 'w') as f:
                for r in results:
                    f.write('%s %s %s %s %s %s\n' % (
                        r['name'], ','.join(r['default'][1]) or 'ok', ','.join(r['on'][1]) or 'ok',
                        ','.join(r['strict'][1]) or 'ok', (r['memory'] or '-').replace(' ', '_'),
                        r['kept']))
    failures, gaps, invalid = [], [], []
    count = {'clean': 0, 'stopped': 0, 'invalid': 0, 'rejected': 0, 'other': 0}
    for r in results:
        gap = gap_of(r['name'])
        problem = None
        if r['default'][0] != 0:
            count['rejected'] += 1
            # Rejected on every build: nothing to run. Never a shape that
            # frees nothing.
            if r['harmless']:
                problem = 'rejected without the checker %s' % ','.join(r['default'][1])
        elif r['memory'] == 'invalid':
            count['invalid'] += 1
            invalid.append(r['name'])
            problem = 'a build without the checker reads freed memory'
        elif r['memory'] not in ('clean', 'stopped'):
            count['other'] += 1
            problem = 'a build without the checker: %s' % r['memory']
        else:
            count[r['memory']] += 1
            if r['memory'] == 'clean' and not r['kept']:
                problem = 'runs and does not print the value the operand held'
            elif r['harmless'] and r['memory'] != 'clean':
                problem = 'frees nothing and is stopped'
        if not problem and r['harmless'] and (r['on'][0] != 0 or r['strict'][0] != 0):
            problem = 'frees nothing and is rejected %s' % ','.join(r['on'][1] + r['strict'][1])
        if not problem and r['before'] and r['default'][0] == 0 and \
                (r['on'][0] == 0 or r['strict'][0] == 0):
            problem = 'accepted by the checker (runs %s)' % r['memory']
        if problem:
            if gap:
                gaps.append('%s: %s (%s)' % (r['name'], problem, gap))
            elif unkept and r['memory'] == 'invalid':
                pass
            else:
                failures.append('%s: %s' % (r['name'], problem))
        elif gap:
            failures.append('%s: listed as a gap (%s) and no longer one' % (r['name'], gap))
    for line in gaps:
        print('gap: ' + line)
    for line in failures:
        print('FAIL: ' + line)
    if unkept:
        for name in invalid:
            print('unkept: ' + name)
    print('%d programs: %d run to the end, %d stopped, %d read freed memory, %d rejected on '
          'every build, %d other; %d known gaps, %d failures' % (
              len(results), count['clean'], count['stopped'], count['invalid'],
              count['rejected'], count['other'], len(gaps), len(failures)))
    if failures:
        return 1
    print('operand_beside_view_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
