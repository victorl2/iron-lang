#!/usr/bin/env python3
"""A view that has no one name is every view it may be (#2427).

The borrow rules name a view by the one list it is a view of. A `var` view
that is assigned, a view chosen by a `match` or on a branch, a slice of
such a view and a `var` copy of a view parameter have none, and the rules
gave up there: a write through the view, a loop over it, a pointer into an
element of it and the view given to a callee that writes through its
parameter were compared with nothing (#2427, #2733, #2751).

This writes one program for every combination of

  use     what is held and how it is changed (USES below): a `for` loop
          over the list and a write through the view, a view of a part
          that is read after such a write, a loop over the view and a
          change of the list by its name, a callee that loops over the view
          it is given, a pointer into an element reached through the view,
          a value lent out of such an element, an operand read before a
          later operand writes through the view
  view    how the view is made (VIEWS below): by the list itself (`name`,
          the reference), a `val`, a `var` that is assigned, one assigned
          on a branch, a `match`, a slice, a `val` bound to a slice, a
          `var` copy of a parameter, a `var` a callee assigns, the
          parameter of a lambda; and two near misses, a `var` and a `match`
          that end as views of another list

and holds each to this:

  - a program that is rejected with the list named (the view `name`), in
    the default mode or with `--borrow-check=strict`, is rejected in that
    mode however the view is made, except for the cells of GAPS, which
    name their issue;
  - a program that `strict` accepts and that is no gap makes no memory
    error and is not stopped in a default build;
  - a near miss is accepted in the default mode, with `on` and with
    `strict`, and its default build runs clean under valgrind.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unheld]

--stride N takes every Nth program (the test suite runs a part; the whole
matrix is run by hand when the naming of a view is changed).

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
var zs: [Holder] = [Holder(5), Holder(6)]
func chg() {
    xs[0] = Holder(8)
    xs[1] = Holder(9)
}
func clr() { xs.clear() }
func grow() { for i in range(40) { xs.push(Holder(i)) } }
func setv(m: ViewMut[Holder]) {
    m[0] = Holder(8)
    m[1] = Holder(9)
}
interface Wr { func put(m: ViewMut[Holder]) -> Void }
object W impl Wr {
    val k: Int
    func put(m: ViewMut[Holder]) -> Void { setv(m) }
}
var wr: Wr = W(1)
interface Change { func go() -> Void }
object Doer impl Change {
    val k: Int
    func go() -> Void { chg() }
}
var doer: Change = Doer(1)
func pick(var o: View[Holder], l: [Holder]) { o = l.view() }
'''

READ = 'println(s.shape.label().upper())'

# use: (declarations; the statements, with @V@ for the view; the view is
#       writable; @V@ is written once, as an argument of a call)
USES = {
    # A loop over the list, and a write through the view (#2427).
    'loop_write': ('', 'for s in xs {\n        @V@[0] = Holder(8)\n        @V@[1] = Holder(9)\n'
                       '        ' + READ + '\n    }', True, False),
    'loop_write_part': ('', 'for s in xs {\n        @V@[0].shape = Circle(name(7))\n'
                            '        @V@[1].shape = Circle(name(7))\n        ' + READ + '\n    }',
                        True, False),
    'loop_callee': ('', 'for s in xs {\n        setv(@V@)\n        ' + READ + '\n    }', True, True),
    'loop_interface': ('', 'for s in xs {\n        wr.put(@V@)\n        ' + READ + '\n    }',
                       True, True),
    'loop_function': ('func run(f: func(ViewMut[Holder]) -> Void, m: ViewMut[Holder]) { f(m) }\n',
                      'for s in xs {\n        run(setv, @V@)\n        ' + READ + '\n    }',
                      True, True),
    # A view of a part of an element, read after a write through the view.
    'live_write': ('', 'val b = xs[0].note.bytes()\n    @V@[0] = Holder(8)\n    println("{b[0]}")',
                   True, False),
    'live_callee': ('', 'val b = xs[0].note.bytes()\n    setv(@V@)\n    println("{b[0]}")',
                    True, True),
    'live_interface': ('', 'val b = xs[0].note.bytes()\n    wr.put(@V@)\n    println("{b[0]}")',
                       True, True),
    # A loop over the view, and a change of the list by its name (#2733).
    'over_assign': ('', 'for s in @V@ {\n        xs[0] = Holder(8)\n        xs[1] = Holder(9)\n'
                        '        ' + READ + '\n    }', False, False),
    'over_callee': ('', 'for s in @V@ {\n        chg()\n        ' + READ + '\n    }', False, False),
    'over_clear': ('', 'for s in @V@ {\n        clr()\n        ' + READ + '\n        break\n    }',
                   False, False),
    'over_interface': ('', 'for s in @V@ {\n        doer.go()\n        ' + READ + '\n    }',
                       False, False),
    # A callee that loops over the view it is given and runs a function
    # it is given beside it.
    'walk_given': ('func walk(v: View[Holder], f: func() -> Void) {\n    for s in v {\n'
                   '        f()\n        ' + READ + '\n    }\n}\n',
                   'walk(@V@, chg)', False, True),
    # A pointer into an element reached through the view (#2747, #2751).
    'ptr_grow': ('func use(p: *Holder) {\n    grow()\n    println(p.note.upper())\n}\n',
                 'use(@V@[0])', False, False),
    'ptr_inner_replace': ('func use(p: *String) {\n    xs[0] = Holder(77)\n'
                          '    println(p.upper())\n}\n',
                          'use(@V@[0].items[0])', False, False),
    # A value lent out of an element reached through the view (#2734).
    'lent_list_grow': ('func use(l: [String]) {\n'
                       '    for i in range(200) { xs[0].items.push(name(3)) }\n'
                       '    println(l[0])\n}\n',
                       'use(@V@[0].items)', False, False),
    'lent_interface_replace': ('func show(s: Shape) {\n    chg()\n'
                               '    println(s.label().upper())\n}\n',
                               'show(@V@[0].shape)', False, False),
    # An operand read before a later operand writes through the view (#2426).
    'operand_later': ('func show2(s: String, t: String) { println("{s} {t}") }\n'
                      'func repl(m: ViewMut[Holder]) -> String {\n    m[0].note = name(7)\n'
                      '    return name(8)\n}\n',
                      'show2(xs[0].note, repl(@V@))', True, True),
}

BRANCH = 'var v = zs.@VIEW@()\n    if xs.len() > 1 { v = xs.@VIEW@() }\n    '

# view: (declarations with @USE@; the statements of main with @USE@; the
#        view as it is written at the use; which uses: 'any', 'read',
#        'arg' (written once as an argument); a near miss)
VIEWS = {
    'name': ('', '@USE@', None, 'any', False),
    'val': ('', 'val v = xs.@VIEW@()\n    @USE@', 'v', 'any', False),
    'var_assigned': ('', 'var v = zs.@VIEW@()\n    v = xs.@VIEW@()\n    @USE@', 'v', 'any', False),
    'var_branch': ('', BRANCH + '@USE@', 'v', 'any', False),
    'match': ('', 'val v = match xs.len() { 2 -> xs.@VIEW@()\n        else -> zs.@VIEW@() }\n'
                  '    @USE@', 'v', 'any', False),
    'match_argument': ('', '@USE@',
                       'match xs.len() { 2 -> xs.@VIEW@()\n        else -> zs.@VIEW@() }',
                       'arg', False),
    'slice': ('', BRANCH + '@USE@', 'v.slice(0, 2)', 'any', False),
    'as_view': ('', 'var v = zs.view_mut()\n    if xs.len() > 1 { v = xs.view_mut() }\n    @USE@',
                'v.as_view()', 'read', False),
    'val_of_var': ('', BRANCH + 'val w = v.slice(0, 2)\n    @USE@', 'w', 'any', False),
    'param_copy': ('func inner(p: @VT@[Holder]) {\n    var v = p\n    v = v.slice(0, 2)\n'
                   '    @USE@\n}\n', 'inner(xs.@VIEW@())', 'v', 'any', False),
    'var_param': ('', 'var v = zs.view()\n    pick(v, xs)\n    @USE@', 'v', 'read', False),
    'lambda_param': ('func give(g: func(@VT@[Holder]) -> Void) { g(xs.@VIEW@()) }\n',
                     'give(func(v: @VT@[Holder]) {\n    @USE@\n    })', 'v', 'any', False),
    # A `var` view parameter that the function itself gives another view.
    'var_param_self': ('func inner(var v: @VT@[Holder], var l: [Holder]) {\n'
                       '    v = l.@VIEW@()\n    @USE@\n}\n',
                       'var v0 = zs.@VIEW@()\n    inner(v0, xs)', 'v', 'any', False),
    # A view that a function returns of the list it is given.
    'var_result': ('func head(l: [Holder]) -> View[Holder] { return l.view() }\n',
                   'var v = head(zs)\n    v = head(xs)\n    @USE@', 'v', 'read', False),
    # Near misses: the view ends as a view of another list.
    'var_other': ('', 'var v = xs.@VIEW@()\n    v = zs.@VIEW@()\n    @USE@', 'v', 'any', True),
    'match_other': ('', 'val v = match xs.len() { 2 -> zs.@VIEW@()\n        else -> zs.@VIEW@() }\n'
                        '    @USE@', 'v', 'any', True),
}

# The use is in a function that is given the view: what it does to the list
# under another name is the caller's to say, with the checker.
IN_CALLEE = ('param_copy', 'lambda_param', 'var_param_self')

# Cells that are accepted where the list by its name is rejected, or that
# are accepted and do not run clean, with the issue that holds them. A key
# is the parts of the name a cell must have.
GAPS = {
    # A value that owns a list or holds an interface value is lent to the
    # call and not copied, and is held by the rule of the operands
    # (borrow_operands.c), by the name of its list. Read out of an element
    # of a view parameter it has no such name: the list is the caller's,
    # and what a caller reads of a callee (the clashes) carries its loops,
    # pointers and views, not the values it lends. So also for a view
    # parameter that is read by its own name.
    # A later operand that writes through a view parameter of the function:
    # the write is placed on the parameter, whose list is the caller's
    # (the operand is kept by a default build, which runs clean). Left by
    # #2426 to the issue of the other values of this kind: both need what
    # a function holds while it changes a parameter handed to its callers.
    'operand_later-param_copy': '#2734',
    'operand_later-lambda_param': '#2734',
    'lent_list_grow-param_copy': '#2734',
    'lent_list_grow-lambda_param': '#2734',
    'lent_interface_replace-param_copy': '#2734',
    'lent_interface_replace-lambda_param': '#2734',
}


def gap_of(name):
    parts = name.split('-')
    for key, issue in GAPS.items():
        if all(part in parts for part in key.split('-')):
            return issue
    return None


def programs():
    out = []
    for uname, (udecls, use, mut, as_arg) in USES.items():
        for vname, (vdecls, setup, expr, kinds, near) in VIEWS.items():
            if kinds == 'read' and mut:
                continue
            if kinds == 'arg' and not as_arg:
                continue
            # The reference: the list itself where the use indexes or loops,
            # a view of it made where it is given to a call.
            if expr is None:
                expr = 'xs.@VIEW@()' if as_arg else 'xs'
            the_use = use.replace('@V@', expr)
            text = PRELUDE + udecls + vdecls.replace('@USE@', the_use)
            text += 'func main() {\n    ' + setup.replace('@USE@', the_use) + '\n}\n'
            text = text.replace('@VIEW@', 'view_mut' if mut else 'view')
            text = text.replace('@VT@', 'ViewMut' if mut else 'View')
            out.append(('%s-%s' % (uname, vname), text, near))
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
    drc, dout = run([ironc, 'check', path])
    res['default'] = (drc, codes(dout))
    if near:
        res['on'] = run([ironc, 'check', '--borrow-check=on', path])[0]
    res['memory'] = None
    # Built and run when it is accepted, and always for the compiler from
    # before (what an unheld cell does).
    if rc == 0 or ('--expect-unheld' in sys.argv and drc == 0):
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
        print('view_no_one_name_matrix SKIPPED (no valgrind)')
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
    failures, differ, gaps = [], [], []
    for r in results:
        use, view = r['name'].split('-')
        ref = by_name.get('%s-name' % use)
        accepted = r['strict'][0] == 0
        gap = gap_of(r['name'])
        if r['near']:
            if not accepted or r['default'][0] != 0 or r['on'] != 0:
                failures.append('%s: a near miss is rejected %s' % (r['name'], r['strict'][1]))
            elif r['memory'] != 'clean':
                failures.append('%s: a near miss runs %s' % (r['name'], r['memory']))
            continue
        missed = None
        if view != 'name' and ref:
            if ref['strict'][0] != 0 and accepted:
                missed = 'accepted with strict, rejected %s by name' % ','.join(ref['strict'][1])
            elif ref['default'][0] != 0 and r['default'][0] == 0 and view not in IN_CALLEE:
                missed = 'accepted in the default mode, rejected %s by name' % ','.join(
                    ref['default'][1])
        if missed:
            if gap:
                gaps.append('%s (%s, runs %s)' % (r['name'], gap, r['memory']))
            else:
                differ.append('%s: %s (runs %s)' % (r['name'], missed, r['memory']))
            continue
        if accepted and r['memory'] != 'clean':
            if gap:
                gaps.append('%s (%s, runs %s)' % (r['name'], gap, r['memory']))
            else:
                failures.append('%s: accepted and runs %s' % (r['name'], r['memory']))
            continue
        if gap:
            failures.append('%s: listed as a gap (%s) and no longer one' % (r['name'], gap))
    for line in gaps:
        print('gap: ' + line)
    for line in differ:
        print(('unheld: ' if unheld else 'FAIL: ') + line)
    for line in failures:
        print(('unheld: ' if unheld else 'FAIL: ') + line)
    print('%d programs, %d accepted where the list by name is rejected, %d known gaps, %d other failures' % (
        len(results), len(differ), len(gaps), len(failures)))
    if (failures or differ) and not unheld:
        return 1
    print('view_no_one_name_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
