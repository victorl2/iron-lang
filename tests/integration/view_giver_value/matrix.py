#!/usr/bin/env python3
"""A function that gives views, itself given as a value (#2991).

`ap(inner)`, with an `ap` that calls its parameter with two views of one
list and an `inner` that holds an element under the one while it writes
through the other, is E0377 since #2734: `ap` says which views it gives
(IRON_OPW_GIVES) and the call that names both compares. In `call(ap, inner)`
with `func call(a, g) { a(g) }` no call named both: `call` said nothing of
running the one with the other, the program was accepted in every mode and
a build without the checker read freed memory (until #2999, which keeps the value for
the call). Now `call` says it (IRON_OPW_PASSES),
and a giver that nothing is known of counts as giving any view.

This writes one program for every combination of

  held    what the function that is given the views holds while it makes
          the change: an interface value lent to a call, a list lent to a
          call, a String read beside a later operand; and near misses: one
          that is done reading before it changes
  giver   what the giver gives: two views of a list of its own, two views
          of a global, a view of a global that the function changes by its
          name, two views of a list behind a handle; and near misses: views
          of two lists, a view of another global
  route   how the giver and the function come together: named in one call
          (the reference), and through a second function in every way that
          is written below

and holds each to this:

  - a program that the reference is rejected for is rejected through every
    route, with `--borrow-check=strict`, and without the checker when every
    function carries `//iron:borrow`, with E0377;
  - a program that is accepted runs clean under valgrind in a build without the checker;
  - a near miss is accepted without the checker, with `on` and with
    `strict`, but where the route hides which giver it is (UNKNOWN) and
    the function does hold a value.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open]

--stride N takes every Nth program beside the reference rows (the test
suite runs a part; the whole matrix is run by hand when the rule changes).
--expect-open is for a compiler from before the change: the cells it
accepts are counted with what valgrind says of them, and are no failures.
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
object Bag {
    var hs: [Holder]
    init() { self.hs = [Holder(1), Holder(2)] }
}
var xs: [Holder] = [Holder(1), Holder(2)]
var ys: [Holder] = [Holder(3), Holder(4)]
var bag: shared Bag = shared Bag()
'''

TWO = 'View[Holder], ViewMut[Holder]'
ONE = 'View[Holder]'

# held: (declarations with @X@ the parameter that makes the change and @SET@
#        the change; the body of the function with @A@ the argument handed
#        on; whether it holds nothing during the change)
HELD = {
    'interface': ('func um(s: Shape@CX@) {\n    @SET@\n    println(s.label().upper())\n}\n',
                  'um(v[0].shape@CA@)', False),
    'list': ('func um(l: [String]@CX@) {\n    @SET@\n    println(l[0].upper())\n}\n',
             'um(v[0].items@CA@)', False),
    'later': ('func later(@X@) -> String {\n    @SET@\n    return name(8)\n}\n'
              'func show(s: String, t: String) { println("{s} {t}") }\n',
              'show(v[0].note, later(@A@))', False),
    'before': ('func um(s: String@CX@) {\n    println(s)\n    @SET@\n}\n'
               'func text(s: Shape) -> String { return s.label() + "." }\n',
               'um(text(v[0].shape)@CA@)', True),
}

# giver: (the type of the function's parameters, what the giver does with
#         `g`, a near miss)
GIVERS = {
    'local': (TWO, 'var l = [Holder(1), Holder(2)]\n    g(l.view(), l.view_mut())', False),
    'global': (TWO, 'g(xs.view(), xs.view_mut())', False),
    'handle': (TWO, 'g(bag.hs.view(), bag.hs.view_mut())', False),
    'one': (ONE, 'g(xs.view())', False),
    'apart': (TWO, 'var l = [Holder(1), Holder(2)]\n    var k = [Holder(1), Holder(2)]\n'
              '    g(l.view(), k.view_mut())', True),
    'other': (ONE, 'g(ys.view())', True),
}

CALL = 'func call(a: func(@G@) -> Void, g: @G@) { a(g) }\n'

# route: (declarations, the statements of main, whether nothing is known of
#         the giver or of the function there). @G@: the type of the function;
#         @LAM@: the function as a lambda; @P@: a parameter `h` of its type
ROUTES = {
    'direct': ('', 'ap(inner)', False),
    'direct_lambda': ('', 'ap(@LAM@)', False),
    'relay': (CALL, 'call(ap, inner)', False),
    'relay_lambda': (CALL, 'call(ap, @LAM@)', False),
    'relay_val': (CALL, 'val a = ap\n    val f = inner\n    call(a, f)', False),
    'swapped': ('func call(g: @G@, a: func(@G@) -> Void) { a(g) }\n', 'call(inner, ap)', False),
    'inner_val': ('func call(a: func(@G@) -> Void, g: @G@) {\n    val b = a\n    val h = g\n'
                  '    b(h)\n}\n', 'call(ap, inner)', False),
    'inner_lambda': ('func call(a: func(@G@) -> Void, g: @G@) {\n    val k = func() { a(g) }\n'
                     '    k()\n}\n', 'call(ap, inner)', False),
    'twice': (CALL + 'func call2(a: func(@G@) -> Void, g: @G@) { call(a, g) }\n',
              'call2(ap, inner)', False),
    'higher': (CALL + 'func top(c: func(func(@G@) -> Void, @G@) -> Void, a: func(@G@) -> Void, '
               'g: @G@) { c(a, g) }\n', 'top(call, ap, inner)', False),
    'recursive': ('func call(a: func(@G@) -> Void, g: @G@, n: Int) {\n'
                  '    if n > 0 { call(a, g, n - 1) } else { a(g) }\n}\n', 'call(ap, inner, 2)',
                  False),
    'method': ('object W {\n    val k: Int\n    readonly func call(a: func(@G@) -> Void, g: @G@) '
               '{ a(g) }\n}\n', 'val w = W(1)\n    w.call(ap, inner)', False),
    'iface': ('interface Caller { readonly func call(a: func(@G@) -> Void, g: @G@) }\n'
              'object W impl Caller {\n    val k: Int\n    readonly func call(a: func(@G@) -> Void, '
              'g: @G@) { a(g) }\n}\n', 'val w: Caller = W(1)\n    w.call(ap, inner)', False),
    'generic': ('func call[T](a: func(T) -> Void, g: T) { a(g) }\n', 'call(ap, inner)', False),
    'named_there': ('func call(a: func(@G@) -> Void) { a(inner) }\n', 'call(ap)', False),
    'lambda_there': ('func call(a: func(@G@) -> Void) {\n    a(@LAM@)\n}\n', 'call(ap)', False),
    'giver_lambda': (CALL, 'call(func(h: @G@) { ap(h) }, inner)', False),
    'giver_there': (CALL + 'func call1(g: @G@) { call(ap, g) }\n', 'call1(inner)', False),
    'giver_var': ('', 'var a = ap\n    a(inner)', True),
    'giver_element': ('', '[ap][0](inner)', True),
    'giver_element_lambda': ('', '[ap][0](@LAM@)', True),
    'giver_result': ('func pick() -> func(@G@) -> Void { return ap }\n', 'pick()(inner)', True),
    'giver_field': ('object W { val a: func(@G@) -> Void }\n', 'val w = W(ap)\n    w.a(inner)', True),
    'giver_relayed': (CALL + 'func pick() -> func(@G@) -> Void { return ap }\n',
                      'call(pick(), inner)', True),
    'stage': ('', '[inner].forEach(ap)', True),
    'each': ('func each[T](fs: [T], f: func(T) -> Void) { for x in fs { f(x) } }\n',
             'each([inner], ap)', True),
    'function_result': (CALL + 'func pick() -> @G@ { return inner }\n', 'call(ap, pick())', True),
}


def programs():
    out = []
    for hname, (decl, body, done) in HELD.items():
        for gname, (params, gives, near) in GIVERS.items():
            for rname, (decls, main, unknown) in ROUTES.items():
                two = params == TWO
                ftype = 'func(%s) -> Void' % params
                sets = 'm[0] = Holder(7)' if two else 'xs[0] = Holder(7)'
                heads = 'v: View[Holder], m: ViewMut[Holder]' if two else 'v: View[Holder]'

                def fill(t):
                    t = t.replace('@CX@', ', m: ViewMut[Holder]' if two else '')
                    t = t.replace('@X@', 'm: ViewMut[Holder]' if two else '')
                    t = t.replace('@CA@', ', m' if two else '').replace('@A@', 'm' if two else '')
                    return t.replace('@SET@', sets)

                lam = 'func(%s) { %s }' % (heads, fill(body))
                text = (PRELUDE + fill(decl) + 'func inner(%s) { %s }\n' % (heads, fill(body)) +
                        'func ap(g: %s) {\n    %s\n}\n' % (ftype, gives) + decls)
                text += 'func main() {\n    ' + main + '\n}\n'
                text = text.replace('@LAM@', lam).replace('@G@', ftype)
                # A near miss of the giver is one only where the giver is
                # known; a function that holds nothing is one everywhere it
                # is known itself.
                hidden = rname in ('function_result', 'stage', 'each')
                ok = (done and not hidden) or (near and not unknown)
                # The structural rule (borrow_structural.c) rejects some of
                # them for reasons of its own, as it did before: a function
                # that changes a global list given to a function value that
                # is not known, or through a lambda or a second value while
                # a view of a global is held; two views behind a handle.
                # And the parameter of a lambda is a function value nothing is
                # known of where the lambda gives it two views (#2734).
                if gname == 'handle' or (gname == 'global' and rname == 'higher') or (
                        gname not in ('apart',) and rname == 'giver_lambda') or (
                        not two and (unknown or rname == 'higher')):
                    ok = False
                must = not near and not done
                out.append(('%s-%s-%s' % (hname, gname, rname), text, ok, must))
    return out


def marked(text):
    return re.sub(r'^( *)((?:readonly )?func (?!\[)\w)', r'\1//iron:borrow\n\1\2', text, flags=re.M)


def run(cmd, timeout=300):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return -9, 'TIMEOUT'


def codes(out):
    return sorted(set(re.findall(r'error\[(E\d{4})\]', out)))


def one(ironc, work, prog, memory):
    name, text, ok, must = prog
    path = os.path.join(work, name + '.iron')
    each = os.path.join(work, name + '.marked.iron')
    with open(path, 'w') as f:
        f.write(text)
    with open(each, 'w') as f:
        f.write(marked(text))
    res = {'name': name, 'ok': ok, 'must': must, 'memory': None}
    rc, out = run([ironc, 'check', '--borrow-check=strict', path])
    res['strict'] = (rc, codes(out))
    rc2, out2 = run([ironc, 'check', '--borrow-check=off', each])
    res['default'] = (rc2, codes(out2))
    if ok:
        res['on'] = run([ironc, 'check', '--borrow-check=on', path])[0]
    if (rc == 0 or memory) and rc != -9:
        exe = os.path.join(work, name + '.bin')
        brc, _ = run([ironc, 'build', '--borrow-check=off', path, '-o', exe], 600)
        if brc != 0:
            res['memory'] = 'no build'
        else:
            vrc, vout = run(['valgrind', '-q', '--error-exitcode=97', '--leak-check=no', exe], 600)
            bad = 'Invalid read' in vout or 'Invalid write' in vout
            res['memory'] = 'invalid' if bad else 'stopped' if vrc != 0 else 'clean'
            os.remove(exe)
    return res


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(args[0]), args[1]
    jobs, stride, only = 4, 1, None
    for i, a in enumerate(args):
        if a == '-j':
            jobs = int(args[i + 1])
        if a == '--stride':
            stride = int(args[i + 1])
        if a == '--only':
            only = args[i + 1]
    still_open = '--expect-open' in args
    progs = programs()
    if '--list' in args:
        for p in progs:
            print(p[0])
        return 0
    if run(['valgrind', '--version'])[0] != 0:
        print('view_giver_value_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    chosen = [p for i, p in enumerate(progs)
              if (not only or only in p[0]) and (p[0].endswith('-direct') or i % stride == 0)]
    with ThreadPoolExecutor(jobs) as ex:
        results = list(ex.map(lambda p: one(ironc, work, p, still_open), chosen))
    failures, missed, counts = [], [], {}
    accepted = rejected = coarse = 0
    for r in results:
        for mode in ('strict', 'default'):
            rc, seen = r[mode]
            if rc != 0 and (not seen or not set(seen) <= {'E0377'}):
                failures.append('%s: rejected %s in %s' % (r['name'], seen, mode))
        if r['strict'][0] != 0 and r['default'][0] != 0:
            rejected += 1
            if r['ok']:
                failures.append('%s: a near miss is rejected' % r['name'])
            elif not r['must']:
                coarse += 1
            continue
        accepted += 1
        if r['ok'] and (r['strict'][0] or r['default'][0] or r['on']):
            failures.append('%s: a near miss is rejected in one mode' % r['name'])
        if r['must']:
            missed.append('%s: accepted (strict %d, default %d), runs %s' % (
                r['name'], r['strict'][0], r['default'][0], r['memory']))
            counts[r['memory']] = counts.get(r['memory'], 0) + 1
        elif r['memory'] != 'clean':
            failures.append('%s: accepted and runs %s' % (r['name'], r['memory']))
    for line in missed:
        print(('open: ' if still_open else 'FAIL: ') + line)
    for line in failures:
        print('FAIL: ' + line)
    print('%d programs: %d rejected (%d of them coarsely), %d accepted, '
          '%d missed %s, %d other failures' % (len(results), rejected, coarse, accepted, len(missed),
                                              sorted(counts.items()), len(failures)))
    if failures or (missed and not still_open):
        return 1
    print('view_giver_value_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
