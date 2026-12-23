#!/usr/bin/env python3
"""An element reached through a view is held by the call that borrows it (#2747).

A call that is given an element of a list by address (a `*T` parameter, a
`var` parameter, the receiver of a method, a value that is lent and not
copied) holds the list until it returns: a callee that adds to the list,
or replaces what the element owns, is E0377 with the checker. The same
element reached through a view of the list (`v[0]` with `val v =
xs.view()`, a view parameter, a slice) started no hold, the call was
accepted, and since a view pins nothing the program read freed memory.

This writes one program for every combination of

  operand  how the call borrows the element (OPERANDS below)
  view     how the element is reached: the list by its name (the
           reference), and the views of VIEWS below
  change   what runs while the callee has the element: the list grown by
           the callee itself, by a function it calls, through an interface
           or by a function it is given (by name, as a lambda); the element
           replaced; the list cleared; and two near misses (another list
           grown, nothing changed)

and holds each to this:

  - a program that `ironc check --borrow-check=strict` rejects with the
    list named (the row `list`) is rejected through a view, except for the
    cells of GAPS, which name their issue;
  - a program that `strict` accepts through a view and that is no gap
    makes no memory error and is not stopped in a default build. (Where
    the list by its name is accepted and stopped by its pin, a change made
    through an interface under a pointer to an element, the view is
    rejected: a view pins nothing);
  - a near miss is accepted in the default mode, with `on` and with
    `strict`, and its default build runs clean under valgrind.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unheld]

--stride N takes every Nth program (the test suite runs a part; the whole
matrix is run by hand when the hold is changed).

--expect-unheld is for a compiler from before the change: the cells whose
verdict differs from the reference are counted with what valgrind says of
them, and are no failures (the evidence of what the hold closed).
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
@METHOD@}
var xs: [Holder] = [Holder(1), Holder(2)]
var ys: [Holder] = [Holder(3), Holder(4)]
var zs: [Holder] = [Holder(5), Holder(6)]
func chg() { for i in range(40) { xs.push(Holder(i)) } }
interface Change { func go() -> Void }
object Doer impl Change {
    val k: Int
    func go() -> Void { chg() }
}
var doer: Change = Doer(1)
'''

# operand: (the callee, with @X@ for an extra parameter and @CHANGE@ for
#           what runs before the read; the call over the element @E@ with
#           @A@ for the extra argument; whether it needs a writable view;
#           whether the callee is a method of Holder)
OPERANDS = {
    'ptr': ('func use(p: *Holder@X@) {\n    @CHANGE@\n    println(p.shape.label().upper())\n}\n',
            'use(@E@@A@)', False, False),
    'ptr_field': ('func use(p: *String@X@) {\n    @CHANGE@\n    println(p.upper())\n}\n',
                  'use(@E@.note@A@)', False, False),
    'ptr_inner': ('func use(p: *String@X@) {\n    @CHANGE@\n    println(p.upper())\n}\n',
                  'use(@E@.items[0]@A@)', False, False),
    'lent_list': ('func use(l: [String]@X@) {\n    @CHANGE@\n    println(l[0].upper())\n}\n',
                  'use(@E@.items@A@)', False, False),
    'lent_element': ('func use(h: Holder@X@) {\n    @CHANGE@\n    println(h.shape.label().upper())\n}\n',
                     'use(@E@@A@)', False, False),
    'lent_interface': ('func use(s: Shape@X@) {\n    @CHANGE@\n    println(s.label().upper())\n}\n',
                       'use(@E@.shape@A@)', False, False),
    'receiver': ('    func poke(@X@) {\n        @CHANGE@\n'
                     '        println(self.shape.label().upper())\n    }\n',
                     '@E@.poke(@A@)', True, True),
    'var_param': ('func use(var p: Holder@X@) {\n    @CHANGE@\n    p.note = name(5)\n'
                  '    println(p.shape.label().upper())\n}\n',
                  'use(@E@@A@)', True, False),
}

# view: (declarations before main with @CALL@, @XP@ (extra parameters) and
#        @XA@ (the extra argument handed on); statements of main before the
#        call, with @CALL@ where the call is written inside them, or None
#        when the call is its own statement; the element; the view type
#        needs `Mut`)
VIEWS = {
    'list': ('', None, 'xs[0]', False),
    'val': ('', 'val v = xs.@VIEW@()\n    @CALL@', 'v[0]', False),
    'slice': ('', 'val v = xs.@VIEW@().slice(0, 2)\n    @CALL@', 'v[0]', False),
    'slice_of_val': ('', 'val w = xs.@VIEW@()\n    val v = w.slice(0, 2)\n    @CALL@', 'v[0]', False),
    'var_once': ('', 'var v = xs.@VIEW@()\n    @CALL@', 'v[0]', False),
    'param': ('func walk(v: @VT@[Holder]@XP@) {\n    @CALL@\n}\n', 'walk(xs.@VIEW@()@WA@)', 'v[0]', False),
    'param_twice': ('func walk(v: @VT@[Holder]@XP@) {\n    @CALL@\n}\n'
                    'func outer(v: @VT@[Holder]@XP@) {\n    walk(v@XH@)\n}\n',
                    'outer(xs.@VIEW@()@WA@)', 'v[0]', False),
    'unbound': ('', None, 'xs.@VIEW@()[0]', False),
    'unbound_slice': ('', None, 'xs.@VIEW@().slice(0, 2)[0]', False),
    'result_unbound': ('func head(l: [Holder]) -> View[Holder] { return l.view().slice(0, 1) }\n',
                       None, 'head(xs)[0]', False),
    'result': ('func head(l: [Holder]) -> View[Holder] { return l.view().slice(0, 1) }\n',
               'val v = head(xs)\n    @CALL@', 'v[0]', False),
    'lambda_param': ('func give(g: func(@VT@[Holder]) -> Void) { g(xs.@VIEW@()) }\n',
                     'give(func(v: @VT@[Holder]) {\n        @CALL@\n    })', 'v[0]', False),
    'var_assigned': ('', 'var v = zs.@VIEW@()\n    if xs.len() > 1 { v = xs.@VIEW@() }\n    @CALL@',
                     'v[0]', False),
}

# change: (what the callee runs, the type of its extra parameter, the
#          extra argument, a near miss)
CHANGES = {
    'grow': ('for i in range(40) { xs.push(Holder(i)) }', None, None, False),
    'grow_callee': ('chg()', None, None, False),
    'replace': ('xs[0] = Holder(77)', None, None, False),
    'clear': ('xs.clear()', None, None, False),
    'interface': ('doer.go()', None, None, False),
    'given_name': ('f()', 'func() -> Void', 'chg', False),
    'given_lambda': ('f()', 'func() -> Void', 'func() { chg() }', False),
    'other_list': ('for i in range(40) { ys.push(Holder(i)) }', None, None, True),
    'nothing': ('val n = xs.len() + ys.len()\n    println("{n}")', None, None, True),
}

# Cells that are accepted through a view where the list by its name is
# rejected, with the issue that holds them. A key is the parts of the name
# a cell must have.
GAPS = {
    # A value that is lent and not copied is held by another rule (the
    # operands in use, borrow_operands.c), by the name of its list. It
    # follows a view the function makes (#2427); a view parameter is a view
    # of a list of the caller's, which has no name there, and what a caller
    # reads of a callee (the clashes) does not carry the values it lends.
    'lent_list-param': '#2734',
    'lent_list-param_twice': '#2734',
    'lent_list-lambda_param': '#2734',
    'lent_element-param': '#2734',
    'lent_element-param_twice': '#2734',
    'lent_element-lambda_param': '#2734',
    'lent_interface-param': '#2734',
    'lent_interface-param_twice': '#2734',
    'lent_interface-lambda_param': '#2734',
}


def gap_of(name):
    parts = name.split('-')
    for key, issue in GAPS.items():
        if all(part in parts for part in key.split('-')):
            return issue
    return None


def programs():
    out = []
    for oname, (callee, call, needs_mut, method) in OPERANDS.items():
        for vname, (decls, setup, elem, _) in VIEWS.items():
            # A writable element is reached through a view that is a `var`.
            if needs_mut and vname not in ('list', 'var_once', 'var_assigned', 'unbound',
                                           'unbound_slice'):
                continue
            # The address of a part of a temporary is E0270, and a `var`
            # parameter takes none (E0267): a receiver and a lent value
            # are what a view that has no name can give.
            if vname.startswith('unbound') or vname == 'result_unbound':
                if oname.startswith('ptr') or oname == 'var_param':
                    continue
            for cname, (change, xtype, xarg, near) in CHANGES.items():
                given = xtype is not None
                walked = vname in ('param', 'param_twice')
                xp = (', ' if not method else '') + 'f: ' + xtype if given else ''
                body = callee.replace('@X@', xp).replace('@CHANGE@', change)
                # Where the callee is called: by main or the lambda (the
                # function is given there), or by a function that hands on
                # the one it was given.
                arg = 'f' if walked else xarg
                a = ((', ' if not method else '') + arg) if given else ''
                the_call = call.replace('@E@', elem).replace('@A@', a)
                d = decls.replace('@XP@', ', f: ' + xtype if given else '')
                d = d.replace('@XH@', ', f' if given else '').replace('@CALL@', the_call)
                wa = ', ' + xarg if given and walked else ''
                main = (setup or '@CALL@').replace('@WA@', wa).replace('@CALL@', the_call)
                view = 'view_mut' if needs_mut else 'view'
                vt = 'ViewMut' if needs_mut else 'View'
                text = PRELUDE.replace('@METHOD@', body if method else '')
                text += '' if method else body
                text += d + 'func main() {\n    ' + main + '\n}\n'
                text = text.replace('@VIEW@', view).replace('@VT@', vt)
                out.append(('%s-%s-%s' % (oname, vname, cname), text, near))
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
        res['default'] = run([ironc, 'check', path])[0]
        res['on'] = run([ironc, 'check', '--borrow-check=on', path])[0]
    res['memory'] = None
    # Built and run when it is accepted, and always for the compiler from
    # before (what an unheld cell does).
    if rc == 0 or '--expect-unheld' in sys.argv:
        exe = os.path.join(work, name + '.bin')
        brc, bout = run([ironc, 'build', path, '-o', exe], 600)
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
        print('view_element_call_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    # The reference rows are always run: a cell is compared with its own.
    chosen = []
    for i, p in enumerate(progs):
        if only and only not in p[0]:
            continue
        if p[0].split('-')[1] == 'list' or i % stride == 0:
            chosen.append(p)
    with ThreadPoolExecutor(jobs) as ex:
        results = list(ex.map(lambda p: one(ironc, work, p), chosen))
    by_name = {r['name']: r for r in results}
    failures, differ, gaps = [], [], []
    for r in results:
        operand, view, change = r['name'].split('-')
        ref = by_name.get('%s-list-%s' % (operand, change))
        accepted = r['strict'][0] == 0
        gap = gap_of(r['name'])
        if r['near']:
            if not accepted or r['default'] != 0 or r['on'] != 0:
                failures.append('%s: a near miss is rejected %s' % (r['name'], r['strict'][1]))
            elif r['memory'] != 'clean':
                failures.append('%s: a near miss runs %s' % (r['name'], r['memory']))
            continue
        if view == 'list':
            continue
        if ref and ref['strict'][0] != 0 and accepted:
            if gap:
                gaps.append('%s (%s, runs %s)' % (r['name'], gap, r['memory']))
            else:
                differ.append('%s: accepted through the view, rejected %s by name (runs %s)' % (
                    r['name'], ','.join(ref['strict'][1]), r['memory']))
            continue
        if gap and ref and ref['strict'][0] != 0:
            failures.append('%s: listed as a gap (%s) and no longer one' % (r['name'], gap))
        if accepted and r['memory'] != 'clean':
            if gap:
                gaps.append('%s (%s, runs %s)' % (r['name'], gap, r['memory']))
            else:
                failures.append('%s: accepted and runs %s' % (r['name'], r['memory']))
    for line in gaps:
        print('gap: ' + line)
    for line in differ:
        print(('unheld: ' if unheld else 'FAIL: ') + line)
    for line in failures:
        print('FAIL: ' + line)
    print('%d programs, %d accepted where the list by name is rejected, %d known gaps, %d other failures' % (
        len(results), len(differ), len(gaps), len(failures)))
    if failures or (differ and not unheld):
        return 1
    print('view_element_call_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
