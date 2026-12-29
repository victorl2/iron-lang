#!/usr/bin/env python3
"""A value lent out of an element of a view parameter is held for the call (#2734).

`use(xs[0].shape)` with a `use` that replaces `xs[0]` and then reads its
parameter is E0377: the value is lent and not copied, and the rule of the
operands in use (borrow_operands.c) compares the place with what the callee
changes. In `func walk(v: View[Holder]) { use(v[0].shape) }` the place is an
element of a list of the caller's, which `walk` cannot name, and the call
was accepted in every mode: a build without the checker read freed memory. Now `walk`
says to its callers what it holds while it makes which change
(IRON_OPW_HELD), and the call that gives the view compares the two.

This writes one program for every combination of

  value   what is held: an element, a list in it and an interface value in
          it lent by value to a call, and a String read for a call while a
          later operand makes the change
  route   how the function that holds it comes by its view: the list by its
          name (the reference), a view parameter, one handed on, one
          handed on by a function that names what makes the change (the
          function or the second view the callee is given: `midway`), a
          `var` copy of it, a method, a method called through an interface, a
          function bound to a `val`, a function given by name to a function
          that calls it with the view it is given, with a view of a global,
          or through a second function, the view parameter of a lambda that
          is given the function's own view parameter or is called with it;
          and near misses: a view of another list, of a local list
  change  what is done while the value is held: the element replaced, by the
          callee, by a function it calls, through an interface, through a
          function it is given (by name, as a lambda), through a second
          view parameter; a list in the element grown; the interface value
          replaced; the list cleared; and near misses (another list
          changed, nothing changed, a second view of another list)

and holds each to this:

  - a program that `ironc check --borrow-check=strict` rejects with the
    list named (the route `name`) is rejected through every other route
    that is no near miss;
  - a program that `strict` accepts runs clean under valgrind in a default
    build, unless the reference is stopped at run time as well;
  - a near miss is accepted without the checker, with `on` and with
    `strict`, and its unchecked build runs clean under valgrind.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unheld]

--stride N takes every Nth program (the test suite runs a part; the whole
matrix is run by hand when the rule is changed).

--expect-unheld is for a compiler from before the change: the cells whose
verdict differs from the reference are counted with what valgrind says of
them, and are no failures (the evidence of what the change closed).
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    readonly func label() -> String { return self.tag }
}
object Holder {
    var shape: Shape
    var note: String
    var items: [String]
    init(i: Int) {
        self.shape = Circle(name(i))
        self.note = name(i + 10)
        self.items = [name(i + 20), name(i + 30)]
    }
}
var xs: [Holder] = [Holder(1), Holder(2)]
var ys: [Holder] = [Holder(3), Holder(4)]
var zs: [Holder] = [Holder(5), Holder(6)]
func rep() { xs[0] = Holder(77) }
interface Change { func go() -> Void }
object Doer impl Change {
    val k: Int
    func go() -> Void { rep() }
}
var doer: Change = Doer(1)
'''

# value: (the declarations, with @X@ for an extra parameter and @CHANGE@
#         for what runs while the value is held; the call over the element
#         @E@, with @A@ for the extra argument)
VALUES = {
    'lent_element': ('func use(h: Holder@X@) {\n    @CHANGE@\n'
                     '    println(h.shape.label().upper())\n}\n', 'use(@E@@A@)'),
    'lent_list': ('func use(l: [String]@X@) {\n    @CHANGE@\n    println(l[0].upper())\n}\n',
                  'use(@E@.items@A@)'),
    'lent_interface': ('func use(s: Shape@X@) {\n    @CHANGE@\n    println(s.label().upper())\n}\n',
                       'use(@E@.shape@A@)'),
    'later_string': ('func later(@X0@) -> String {\n    @CHANGE@\n    return name(8)\n}\n'
                     'func show(s: String, t: String) { println("{s} {t}") }\n',
                     'show(@E@.note, later(@A0@))'),
}

WALK = 'func walk(v: View[Holder]@XP@) {\n    @CALL@\n}\n'
APPLY = 'func apply(g: func(View[Holder]) -> Void, v: View[Holder]) { g(v) }\n'

# route: (declarations with @CALL@, @XP@ (the extra parameter) and @XH@
#         (the extra argument handed on); the statements of main, with @WA@
#         for the extra argument; the element; whether an extra argument
#         can go this way; a near miss)
ROUTES = {
    'name': ('', '@CALL@', 'xs[0]', True, False),
    'param': (WALK, 'walk(xs.view()@WA@)', 'v[0]', True, False),
    'handed': (WALK + 'func outer(v: View[Holder]@XP@) {\n    walk(v.slice(0, 2)@XH@)\n}\n',
               'outer(xs.view()@WA@)', 'v[0]', True, False),
    'midway': (WALK + 'func outer(v: View[Holder]) {\n    walk(v@WM@)\n}\n',
               'outer(xs.view())', 'v[0]', True, False),
    'var_copy': ('func walk(p: View[Holder]@XP@) {\n    var v = p\n    v = v.slice(0, 2)\n'
                 '    @CALL@\n}\n', 'walk(xs.view()@WA@)', 'v[0]', True, False),
    'method': ('object W {\n    val k: Int\n    func walk(v: View[Holder]@XP@) {\n'
               '        @CALL@\n    }\n}\n', 'var w = W(1)\n    w.walk(xs.view()@WA@)', 'v[0]',
               True, False),
    'iface': ('interface Walker { func walk(v: View[Holder]) -> Void }\n'
              'object W impl Walker {\n    val k: Int\n'
              '    func walk(v: View[Holder]) -> Void {\n        @CALL@\n    }\n}\n',
              'var w: Walker = W(1)\n    w.walk(xs.view())', 'v[0]', False, False),
    'bound': (WALK, 'val f = walk\n    f(xs.view())', 'v[0]', False, False),
    'given': (WALK + APPLY, 'apply(walk, xs.view())', 'v[0]', False, False),
    'given_global': (WALK + 'func give(g: func(View[Holder]) -> Void) { g(xs.view()) }\n',
                     'give(walk)', 'v[0]', False, False),
    'given_twice': (WALK + APPLY +
                    'func apply2(g: func(View[Holder]) -> Void, v: View[Holder]) { apply(g, v) }\n',
                    'apply2(walk, xs.view())', 'v[0]', False, False),
    'lambda_given': (APPLY + 'func outer(w: View[Holder]) {\n'
                     '    apply(func(v: View[Holder]) {\n        @CALL@\n    }, w)\n}\n',
                     'outer(xs.view())', 'v[0]', False, False),
    'lambda_called': ('func outer(w: View[Holder]) {\n    val l = func(v: View[Holder]) {\n'
                      '        @CALL@\n    }\n    l(w)\n}\n', 'outer(xs.view())', 'v[0]', False,
                      False),
    'lambda_main': (APPLY, 'apply(func(v: View[Holder]) {\n        @CALL@\n    }, xs.view())',
                    'v[0]', False, False),
    'other': (WALK, 'walk(zs.view()@WA@)', 'v[0]', True, True),
    'local': (WALK, 'val ls = [Holder(7), Holder(8)]\n    walk(ls.view()@WA@)', 'v[0]', True, True),
    'given_other': (WALK + APPLY, 'apply(walk, zs.view())', 'v[0]', False, True),
}

# change: (what runs, the type of the extra parameter `x`, the extra
#          argument, a near miss)
CHANGES = {
    'replace': ('xs[0] = Holder(77)', None, None, False),
    'replace_callee': ('rep()', None, None, False),
    'grow_inner': ('for i in range(40) { xs[0].items.push(name(i)) }', None, None, False),
    'part': ('xs[0].shape = Circle(name(4))', None, None, False),
    'clear': ('xs.clear()', None, None, False),
    'interface': ('doer.go()', None, None, False),
    'given_name': ('x()', 'func() -> Void', 'rep', False),
    'given_lambda': ('x()', 'func() -> Void', 'func() { rep() }', False),
    'viewmut': ('x[0] = Holder(77)', 'ViewMut[Holder]', 'xs.view_mut()', False),
    'viewmut_other': ('x[0] = Holder(77)', 'ViewMut[Holder]', 'ys.view_mut()', True),
    'other_list': ('ys[0] = Holder(77)', None, None, True),
    'nothing': ('val n = xs.len() + ys.len()\n    println("{n}")', None, None, True),
}


# The rules a program of the matrix may be rejected by: the operands in use
# and, for a view beside a change of its list, the view rule.
RULES = {'E0377', 'E0370'}


def programs():
    out = []
    for vname, (decl, call) in VALUES.items():
        for rname, (decls, main, elem, extra, near_route) in ROUTES.items():
            for cname, (change, xtype, xarg, near_change) in CHANGES.items():
                given = xtype is not None
                if given and not extra:
                    continue
                # A view of the list beside the list by its name is another
                # question (E0370, the view rule).
                if rname == 'name' and cname.startswith('viewmut'):
                    continue
                body = decl.replace('@CHANGE@', change)
                body = body.replace('@X@', ', x: ' + xtype if given else '')
                body = body.replace('@X0@', 'x: ' + xtype if given else '')
                by_name = rname == 'name'
                arg = xarg if by_name else 'x'
                the_call = call.replace('@E@', elem)
                the_call = the_call.replace('@A@', ', ' + arg if given else '')
                the_call = the_call.replace('@A0@', arg if given else '')
                d = decls.replace('@XP@', ', x: ' + xtype if given else '')
                d = d.replace('@XH@', ', x' if given else '').replace('@CALL@', the_call)
                d = d.replace('@WM@', ', ' + xarg if given else '')
                m = main.replace('@WA@', ', ' + xarg if given else '').replace('@CALL@', the_call)
                text = PRELUDE + body + d + 'func main() {\n    ' + m + '\n}\n'
                out.append(('%s-%s-%s' % (vname, rname, cname), text, near_route or near_change))
    return out


def run(cmd, timeout=300):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return -9, 'TIMEOUT'


def codes(out):
    found = set()
    for word in out.replace('[', ' ').replace(']', ' ').split():
        if len(word) == 5 and word[0] == 'E' and word[1:].isdigit():
            found.add(word)
    return sorted(found)


def one(ironc, work, prog):
    name, text, near = prog
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    res = {'name': name, 'near': near}
    rc, out = run([ironc, 'check', '--borrow-check=strict', path])
    res['strict'] = (rc, codes(out))
    if near:
        res['default'] = run([ironc, 'check', '--borrow-check=off', path])[0]
        res['on'] = run([ironc, 'check', '--borrow-check=on', path])[0]
    res['memory'] = None
    # Built and run when it is accepted, and always for the compiler from
    # before (what an unheld cell does).
    if rc == 0 or '--expect-unheld' in sys.argv:
        exe = os.path.join(work, name + '.bin')
        brc, bout = run([ironc, 'build', '--borrow-check=off', path, '-o', exe], 600)
        if brc != 0:
            res['memory'] = 'no build'
        else:
            vrc, vout = run(['valgrind', '-q', '--error-exitcode=97', '--leak-check=no', exe], 600)
            if 'Invalid read' in vout or 'Invalid write' in vout:
                res['memory'] = 'invalid'
            elif vrc != 0:
                res['memory'] = 'stopped'
            else:
                res['memory'] = 'clean'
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
    unheld = '--expect-unheld' in args
    progs = programs()
    if '--list' in args:
        for name, _, _ in progs:
            print(name)
        return 0
    if run(['valgrind', '--version'])[0] != 0:
        print('view_param_lent_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    # The reference rows are always run: a cell is compared with its own.
    chosen = []
    for i, p in enumerate(progs):
        if only and only not in p[0]:
            continue
        if p[0].split('-')[1] == 'name' or i % stride == 0:
            chosen.append(p)
    with ThreadPoolExecutor(jobs) as ex:
        results = list(ex.map(lambda p: one(ironc, work, p), chosen))
    by_name = {r['name']: r for r in results}
    failures, differ = [], []
    counts, seen = {}, {}
    for r in results:
        value, route, change = r['name'].split('-')
        ref = by_name.get('%s-name-%s' % (value, change))
        accepted = r['strict'][0] == 0
        if r['near']:
            if not accepted or r['default'] != 0 or r['on'] != 0:
                failures.append('%s: a near miss is rejected %s' % (r['name'], r['strict'][1]))
            elif r['memory'] != 'clean':
                failures.append('%s: a near miss runs %s' % (r['name'], r['memory']))
            continue
        if not accepted:
            for code in r['strict'][1]:
                seen[code] = seen.get(code, 0) + 1
            # Rejected for what the matrix is about, and for nothing else (a
            # mistake in a program of the matrix would pass as a rejection).
            if not set(r['strict'][1]) <= RULES or not r['strict'][1]:
                failures.append('%s: rejected %s' % (r['name'], r['strict'][1]))
        if route == 'name':
            continue
        if ref and ref['strict'][0] != 0 and accepted:
            differ.append('%s: accepted through the view, rejected %s by name (runs %s)' % (
                r['name'], ','.join(ref['strict'][1]), r['memory']))
            counts[r['memory']] = counts.get(r['memory'], 0) + 1
            continue
        if accepted and r['memory'] != 'clean' and not (ref and ref['memory'] == r['memory']):
            failures.append('%s: accepted and runs %s' % (r['name'], r['memory']))
    for line in differ:
        print(('unheld: ' if unheld else 'FAIL: ') + line)
    for line in failures:
        print('FAIL: ' + line)
    print('rejected with: %s' % sorted(seen.items()))
    print('%d programs, %d accepted where the list by name is rejected %s, %d other failures' % (
        len(results), len(differ), sorted(counts.items()), len(failures)))
    if failures or (differ and not unheld):
        return 1
    print('view_param_lent_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
