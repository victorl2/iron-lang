#!/usr/bin/env python3
"""The list a slice, a subscript, a `get` or an element store works in, whose
bounds or index run code that frees it (#2892).

An expression that works inside a list reads or locates the list, then runs
its other operands: the bounds of a slice, the index of a subscript, of
`get`, of `get_unchecked`, of an element assignment, of `set` and of
`set_unchecked`. A bound or an index that replaces the element the list
lies in frees the list. A build without the checker kept nothing meanwhile for the
slice, for `get_unchecked` and for the three stores: it read and wrote the
buffer that was freed.

This writes one program for every combination of

  op      the operation (OPS below): the read `xs[i]`, `get`,
          `get_unchecked`, a slice with a computed end or start bound and
          a slice that is an argument, the element assignment, `set`,
          `set_unchecked` and the compound assignment
  kind    what the list holds (KINDS below): a String, a number, an object
          that owns a String, an interface value
  way     how the index reaches the list (WAYS below). The list is a field
          of an element of a list that is a global, a local written
          through a writable view, by a lambda that captures the view or
          the list, or given as a `var` argument; of a field of a global
          object; of an object behind a `shared` handle; of an element of
          an array of fixed size; of `self`; or it is a global itself. The
          index replaces the element, replaces the list alone, grows it
          past its capacity, or clears the outer list. One way has a
          computed index below the list, which runs once and first; two
          free nothing (an index that only computes, an element replaced
          where it is). The ways named `null_` and `is_` reach the list
          through a `var` of the function that a null check or a type
          test narrowed (#2997): the list itself, an element of it, a
          field of the object in it, behind a `shared` handle in it; the
          index replaces the list, grows it, or replaces the object, the
          element or the handle

and holds each to this:

  - built without the checker it makes no memory error and leaks nothing:
    it runs to its end, or is stopped by the pin of the list or by a bounds
    check;
  - a store runs to its end and lands in the list the index left: the
    program prints the value it stored (the target is found after the index
    and the value have run, as for a compound assignment);
  - a way that frees nothing runs to its end;
  - where the index frees or moves the list, `--borrow-check=on` and
    `strict` reject it (E0377), and they accept a way that frees nothing.

Usage: matrix.py IRONC WORK_DIR [-j N] [--stride N] [--only SUBSTRING]
                 [--list] [--dump FILE] [--expect-unkept]
--expect-unkept is for a compiler from before the change: it passes when at
least one program reads or writes freed memory, and prints how many.
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'
LEAF = 'object Leaf { var label: String\n    init(i: Int) { self.label = name(i) } }\n'
IFACE = '''interface Shape { readonly func area() -> Int }
object Sq impl Shape { val s: Int
    val tag: String
    readonly func area() -> Int { return self.s * self.s } }
object Ci impl Shape { val r: Int
    readonly func area() -> Int { return 3 * self.r * self.r } }
'''


def text(i):
    return 'name number %s long enough for the heap' % i


# kind: the element type, an element made of `i`, an expression that shows
# element `e` as a String, what that prints for the element made of `i`.
KINDS = {
    'str': ('String', lambda i: 'name(%s)' % i, lambda e: e, text),
    'int': ('Int', lambda i: '%s' % i, lambda e: '"{%s}"' % e, lambda i: '%s' % i),
    'obj': ('Leaf', lambda i: 'Leaf(%s)' % i, lambda e: '%s.label' % e, text),
    'iface': ('Shape', lambda i: 'Sq(%s, name(%s))' % (i, i), lambda e: '"{%s.area()}"' % e,
              lambda i: '%s' % (i * i)),
}

STORES = ('assign', 'set', 'setu', 'compound')


def decls(kind):
    t, mk, _, _ = KINDS[kind]
    return NAME + LEAF + IFACE + '''object In {
    var items: [%s]
    init(i: Int) { self.items = [%s, %s, %s] }
}
''' % (t, mk('i'), mk('i + 1'), mk('i + 2'))


def ops(kind):
    """op -> (statements for the list B and the index I, what a store prints)"""
    _, mk, show, shown = KINDS[kind]
    o = {
        'read': (lambda B, I: 'println(%s)' % show('%s[%s]' % (B, I)), None),
        'get': (lambda B, I: 'println(%s)' % show('%s.get(%s)' % (B, I)), None),
        'getu': (lambda B, I: 'println(%s)' % show('%s.get_unchecked(%s)' % (B, I)), None),
        'assign': (lambda B, I: '%s[%s] = %s\n    println(%s)' % (B, I, mk(70), show('%s[1]' % B)),
                   shown(70)),
        'set': (lambda B, I: '%s.set(%s, %s)\n    println(%s)' % (B, I, mk(71), show('%s[1]' % B)),
                shown(71)),
        'setu': (lambda B, I: '%s.set_unchecked(%s, %s)\n    println(%s)' % (B, I, mk(72), show('%s[1]' % B)),
                 shown(72)),
    }
    if kind != 'iface':   # a list of interface values has no slice (E0202)
        o['slice_end'] = (lambda B, I: 'val l = %s[0..%s]\n    println(%s)' % (B, I, show('l[0]')), None)
        o['slice_start'] = (lambda B, I: 'val l = %s[%s..2]\n    println(%s)' % (B, I, show('l[0]')), None)
        o['slice_arg'] = (lambda B, I: 'println("{%s[0..%s].len()}")' % (B, I), None)
    if kind in ('int', 'str'):
        o['compound'] = (lambda B, I: '%s[%s] += %s\n    println(%s)' % (B, I, mk(5), show('%s[1]' % B)), None)
    return o


RUN = 'func run(f: func() -> Void) -> Int { f()\n    return 1 }\n'


def ways(kind):
    """way -> (declarations, statements of main before the operation, the
    list, the index, whether the index frees nothing[, the test the
    operation stands under])"""
    t, mk, _, _ = KINDS[kind]
    three = '[%s, %s, %s]' % (mk(9), mk(10), mk(11))
    changes = {
        'elem': '{L}[0] = In(9)',
        'list': '{L}[0].items = ' + three,
        'grow': 'var j = 0\n    while j < 40 {\n        {L}[0].items.push(%s)\n        j += 1\n    }' % mk(9),
        'clear': '{L}.clear()\n    {L}.push(In(5))\n    {L}.push(In(6))',
    }
    w = {}
    for what, stmt in changes.items():
        w['global_' + what] = (
            'var gg: [In] = [In(1), In(2)]\nfunc at() -> Int {\n    %s\n    return 1\n}\n' % stmt.replace('{L}', 'gg'),
            '', 'gg[0].items', 'at()', False)
        w['varparam_' + what] = (
            'func at(var xs: [In]) -> Int {\n    %s\n    return 1\n}\n' % stmt.replace('{L}', 'xs'),
            'var gs = [In(1), In(2)]', 'gs[0].items', 'at(gs)', False)
        if what not in ('elem', 'list'):
            continue
        w['view_' + what] = (
            'func at(m: ViewMut[In]) -> Int {\n    %s\n    return 1\n}\n' % stmt.replace('{L}', 'm'),
            'var gs = [In(1), In(2)]\n    val m = gs.view_mut()', 'gs[0].items', 'at(m)', False)
        w['lambda_view_' + what] = (
            RUN, 'var gs = [In(1), In(2)]\n    val m = gs.view_mut()', 'gs[0].items',
            'run(func() { %s })' % stmt.replace('{L}', 'm'), False)
        w['lambda_' + what] = (
            RUN, 'var gs = [In(1), In(2)]', 'gs[0].items',
            'run(func() { %s })' % stmt.replace('{L}', 'gs'), False)
    w['outer_index_elem'] = (
        'var gg: [In] = [In(1), In(2)]\nvar calls: [Int] = []\n'
        'func k() -> Int { calls.push(1)\n    return 0 }\n'
        'func at() -> Int {\n    calls.push(2)\n    gg[0] = In(9)\n    return 1\n}\n',
        '', 'gg[k()].items', 'at()', False)
    w['holder_field'] = (
        'object Holder { var inner: In\n    init() { self.inner = In(1) } }\nvar h: Holder = Holder()\n'
        'func at() -> Int {\n    h.inner = In(9)\n    return 1\n}\n',
        '', 'h.inner.items', 'at()', False)
    w['shared_handle'] = (
        'object Holder { var inner: In\n    init() { self.inner = In(1) } }\n'
        'func at(s: shared Holder) -> Int {\n    s.inner = In(9)\n    return 1\n}\n',
        'val s = shared Holder()', 's.inner.items', 'at(s)', False)
    w['fixed_array_elem'] = (
        'var ga: [In; 2] = [In(1), In(2)]\nfunc at() -> Int {\n    ga[0] = In(9)\n    return 1\n}\n',
        '', 'ga[0].items', 'at()', False)
    w['whole_global'] = (
        'var g: [%s] = [%s, %s, %s]\nfunc at() -> Int {\n    g = %s\n    return 1\n}\n' % (
            t, mk(1), mk(2), mk(3), three),
        '', 'g', 'at()', False)
    w['whole_global_elem'] = (
        'var g: [%s] = [%s, %s, %s]\nfunc at() -> Int {\n    g[2] = %s\n    return 1\n}\n' % (
            t, mk(1), mk(2), mk(3), mk(8)),
        '', 'g', 'at()', True)
    # A `var` of the function that a test narrowed (#2997).
    grow = 'var j = 0\n    while j < 40 {\n        {L}.push(%s)\n        j += 1\n    }' % mk(9)
    box = ('interface Hold { func size() -> Int }\n'
           'object Bag impl Hold {\n    var items: [%s]\n    var other: Int\n'
           '    init(i: Int) { self.items = [%s, %s, %s]\n        self.other = i }\n'
           '    func size() -> Int { return self.items.len() }\n'
           '    func swap() -> Int {\n        self.items = %s\n        return 1\n    }\n'
           '    func grow() -> Int {\n        %s\n        return 1\n    }\n'
           '    func count() -> Int {\n        self.other += 1\n        return 1\n    }\n}\n'
           'object Nil impl Hold { val z: Int\n    func size() -> Int { return 0 } }\n' % (
               t, mk('i'), mk('i + 1'), mk('i + 2'), three,
               grow.replace('{L}', 'self.items').replace('\n    ', '\n        ')))
    first = '[%s, %s, %s]' % (mk(1), mk(2), mk(3))
    for what, stmt in (('list', 'xs = ' + three), ('grow', grow.replace('{L}', 'xs'))):
        at = 'func at(var xs: [%s]) -> Int {\n    %s\n    return 1\n}\n' % (t, stmt)
        w['null_whole_' + what] = (at, 'var s: [%s]? = %s' % (t, first), 's', 'at(s)', False,
                                   's != null')
        w['null_field_' + what] = (at, 'var s: In? = In(1)', 's.items', 'at(s.items)', False,
                                   's != null')
        w['is_field_' + what] = (box + at, 'var s: Hold = Bag(1)', 's.items', 'at(s.items)', False,
                                 's is Bag')
    for test, decl in (('null', 'var s: Bag? = Bag(1)'), ('is', 'var s: Hold = Bag(1)')):
        cond = 's != null' if test == 'null' else 's is Bag'
        for m in ('swap', 'grow'):
            w['%s_method_%s' % (test, m)] = (box, decl, 's.items', 's.%s()' % m, False, cond)
        w[test + '_method_quiet'] = (box, decl, 's.items', 's.count()', True, cond)
    w['null_object'] = ('func at(var h: In) -> Int {\n    h = In(9)\n    return 1\n}\n',
                        'var s: In? = In(1)', 's.items', 'at(s)', False, 's != null')
    w['is_object'] = (box + 'func at(var h: Hold) -> Int {\n    h = Bag(9)\n    return 1\n}\n',
                      'var s: Hold = Bag(1)', 's.items', 'at(s)', False, 's is Bag')
    w['null_nested'] = (
        'func at(var xs: [In]) -> Int {\n    xs[0] = In(9)\n    return 1\n}\n',
        'var s: [In]? = [In(1), In(2)]', 's[0].items', 'at(s)', False, 's != null')
    w['null_outer_index'] = (
        'var calls: [Int] = []\nfunc k() -> Int { calls.push(1)\n    return 0 }\n'
        'func at(var xs: [In]) -> Int {\n    calls.push(2)\n    xs[0] = In(9)\n    return 1\n}\n',
        'var s: [In]? = [In(1), In(2)]', 's[k()].items', 'at(s)', False, 's != null')
    w['null_handle_list'] = (
        'func at(h: shared In) -> Int {\n    h.items = %s\n    return 1\n}\n' % three,
        'var s: shared In? = shared In(1)', 's.items', 'at(s)', False, 's != null')
    w['null_pure'] = ('func at() -> Int { return 1 }\n', 'var s: [%s]? = %s' % (t, first),
                      's', 'at()', True, 's != null')
    w['pure_index'] = (
        'var gg: [In] = [In(1), In(2)]\nfunc at() -> Int { return 1 }\n', '', 'gg[0].items', 'at()', True)
    return w


def self_way(kind, op_text):
    """The list is reached through `self` and the index is a method of the
    same object that replaces the element."""
    return ('object Book {\n    var ins: [In]\n    init() { self.ins = [In(1), In(2)] }\n'
            '    func swap() -> Int {\n        self.ins[0] = In(9)\n        return 1\n    }\n'
            '    func work() {\n        %s\n    }\n}\n' % op_text.replace('\n    ', '\n        '),
            'var b = Book()\n    b.work()')


def programs():
    """(name, source, op, harmless, what a store prints or None)"""
    out = []
    for kind in KINDS:
        O, W = ops(kind), ways(kind)
        for wn, (pre, setup, B, I, harmless, *test) in W.items():
            for on, (f, stored) in O.items():
                src = decls(kind) + pre + 'func main() {\n'
                if setup:
                    src += '    ' + setup + '\n'
                body = f(B, I)
                if test:
                    body = 'if %s {\n        %s\n    }' % (test[0], body.replace('\n    ', '\n        '))
                src += '    ' + body + '\n'
                if 'calls' in pre:
                    src += '    println("{calls[0]} {calls[1]}")\n'
                src += '}\n'
                out.append(('%s__%s__%s' % (on, kind, wn), src, on, harmless, stored))
        for on, (f, stored) in O.items():
            pre, body = self_way(kind, f('self.ins[0].items', 'self.swap()'))
            src = decls(kind) + pre + 'func main() {\n    ' + body + '\n}\n'
            out.append(('%s__%s__self_elem' % (on, kind), src, on, False, stored))
    return out


def run(cmd, timeout=300):
    try:
        p = subprocess.run(cmd, capture_output=True, timeout=timeout)
        return p.returncode, (p.stdout + p.stderr).decode(errors='replace')
    except subprocess.TimeoutExpired:
        return -99, 'TIMEOUT'
    except OSError as e:
        return -98, str(e)


def codes(text_):
    return sorted(set(re.findall(r'E0\d+', text_)))


def one(ironc, work, prog):
    name, src, op, harmless, stored = prog
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(src)
    r = {'name': name, 'op': op, 'harmless': harmless, 'stored': stored, 'memory': None, 'out': ''}
    for mode, flag in (('default', None), ('on', '--borrow-check=on'), ('strict', '--borrow-check=strict')):
        rc, o = run([ironc, 'check', '--borrow-check=off', path] + ([flag] if flag else []), 120)
        r[mode] = (rc, codes(o))
    if r['default'][0] != 0:
        return r
    exe = os.path.join(work, name + '.bin')
    rc, o = run([ironc, 'build', '--borrow-check=off', path, '-o', exe])
    if rc != 0:
        r['memory'] = 'does not build: ' + (o.strip().splitlines() or [''])[0][:120]
        return r
    rc, o = run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                 '--errors-for-leak-kinds=definite,indirect', exe], 120)
    try:
        os.remove(exe)
    except OSError:
        pass
    lines = [l for l in o.splitlines() if not l.startswith('==')]
    r['out'] = '\n'.join(lines)
    if re.search(r'Invalid (read|write|free)|uninitialised', o):
        r['memory'] = 'invalid'
    elif 'definitely lost' in o or 'indirectly lost' in o:
        r['memory'] = 'leak'
    elif rc == 0:
        r['memory'] = 'clean'
    elif 'list changed while' in o or 'index out of bounds' in o:
        r['memory'] = 'stopped'
    else:
        r['memory'] = 'exit %d' % rc
    return r


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, dump = 4, 1, None, None
    for i, a in enumerate(args):
        if a == '-j':
            jobs = int(args[i + 1])
        if a == '--stride':
            stride = int(args[i + 1])
        if a == '--only':
            only = args[i + 1]
        if a == '--dump':
            dump = args[i + 1]
    unkept = '--expect-unkept' in args
    progs = programs()
    if '--list' in args:
        for p in progs:
            print(p[0])
        return 0
    if run(['valgrind', '--version'])[0] != 0:
        print('index_operand_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    chosen = [p for i, p in enumerate(progs) if (not only or only in p[0]) and i % stride == 0]
    with ThreadPoolExecutor(jobs) as ex:
        results = list(ex.map(lambda p: one(ironc, work, p), chosen))
    if dump:
        with open(dump, 'w') as f:
            for r in results:
                f.write('%s %s %s %s %s\n' % (
                    r['name'], ','.join(r['default'][1]) or 'ok', ','.join(r['on'][1]) or 'ok',
                    ','.join(r['strict'][1]) or 'ok', (r['memory'] or '-').replace(' ', '_')))
    failures, invalid = [], []
    count = {'clean': 0, 'stopped': 0, 'invalid': 0, 'rejected': 0, 'other': 0}
    for r in results:
        problem = None
        if r['default'][0] != 0:
            count['rejected'] += 1
            problem = 'rejected without the checker %s' % ','.join(r['default'][1])
        elif r['memory'] == 'invalid':
            count['invalid'] += 1
            invalid.append(r['name'])
            problem = 'a build without the checker reads or writes freed memory'
        elif r['memory'] not in ('clean', 'stopped'):
            count['other'] += 1
            problem = 'a build without the checker: %s' % r['memory']
        else:
            count[r['memory']] += 1
            first = r['out'].splitlines()[0] if r['out'] else ''
            if r['harmless'] and r['memory'] != 'clean':
                problem = 'frees nothing and is stopped'
            elif r['op'] in STORES and r['memory'] != 'clean':
                problem = 'a store is stopped'
            elif r['stored'] is not None and first != r['stored']:
                problem = 'the store is not in the list the index left: prints %r, not %r' % (
                    first, r['stored'])
            elif 'outer_index' in r['name'] and r['memory'] == 'clean' and \
                    not r['out'].rstrip().endswith('1 2'):
                problem = 'the index below the list did not run first'
        checker_ok = r['on'][0] == 0 and r['strict'][0] == 0
        checker_rejects = 'E0377' in r['on'][1] and 'E0377' in r['strict'][1]
        if not problem and r['harmless'] and not checker_ok:
            problem = 'frees nothing and is rejected %s' % ','.join(r['on'][1] + r['strict'][1])
        if not problem and not r['harmless'] and not checker_rejects:
            problem = 'not E0377 with the checker (on: %s, strict: %s)' % (
                ','.join(r['on'][1]) or 'accepted', ','.join(r['strict'][1]) or 'accepted')
        if problem and not (unkept and r['memory'] == 'invalid'):
            failures.append('%s: %s' % (r['name'], problem))
    for line in failures:
        print('FAIL: ' + line)
    summary = '%d programs: %d run clean, %d stopped, %d read or write freed memory, %d rejected, %d other' % (
        len(results), count['clean'], count['stopped'], count['invalid'], count['rejected'], count['other'])
    if unkept:
        if not invalid:
            print('FAIL: no program reads or writes freed memory with this compiler')
            return 1
        print('index_operand_matrix unkept: ' + summary)
        return 1 if failures else 0
    if failures:
        print('index_operand_matrix FAILED (%s)' % summary)
        return 1
    print('index_operand_matrix OK (%s)' % summary)
    return 0


if __name__ == '__main__':
    sys.exit(main())
