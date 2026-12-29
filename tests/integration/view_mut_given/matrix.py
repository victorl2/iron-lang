#!/usr/bin/env python3
"""A writable view of what a `for` loop is over, given to code that has no
body to read where it is called (#2725): every combination of what the loop
is over, how the view is made, who is given it and what that does with it.

An element assigned through a `ViewMut` is an element of what it is a view
of assigned, and the variable of a loop over that is the element as it sits
there. A function the code names is read for it; a method called through an
interface is one of its implementations, and a function value has no body
at all.

  loop    fixed        an array of fixed size, a local
          bounded      a bounded vector, a local
          list         a list, a local
          header       `for s in xs.view()`, xs a list
          valview      a `val` bound to a view of a list
          fixedview    a `val` bound to a view of an array of fixed size
          slice        `for s in ys.view().slice(0, 2)`, an array
          asview       `m.as_view()` of a `val m = ys.view_mut()`
          global       an array of fixed size that is a global
          field        an array of fixed size in a field of `self`
  give    fresh        `ys.view_mut()` written as the argument
          val          a `val m = ys.view_mut()` bound before the loop
          slice        `ys.view_mut().slice(0, 2)`
  route   named        a function the code names (the rule before #2725)
          iface        a method called through an interface
          ifaceglobal  the same, the interface value a global
          relay        a function that gives its view parameter to a
                       method called through an interface
          relayslice   the same, giving a slice of its parameter
          field        a function value read out of a field
          element      a function value read out of a list
          param        a function parameter of the function that loops
          relayfield   a function that gives its view parameter to a
                       function value read out of a field
          sharedfield  a function value read out of a field of an object
                       behind a `shared` handle
          helper       a function that is given the array itself (`var`)
                       and gives a view of it to a method called through
                       an interface
          ifacevar     a method called through an interface that is given
                       the array itself (`var`) and gives a view of it to
                       a function the code names
  does    replace      the element is assigned
          part         a part of the element that owns memory is assigned
          method       a method of the element assigns a part of it (the
                       view is a `var` parameter, and a `var` binding)
          varparam     the element is given to a `var` parameter of a
                       function that assigns it (the same)
          read         the view is only read
  kind    holder       the element holds an interface value
          string       the element is a String
          int          the element is an Int: nothing is released

A cell is rejected (E0377 and nothing else, with --borrow-check=on, with
strict, and without the checker when the function that loops carries
//iron:borrow) when the code may assign an element that owns memory: every
`replace`, `part`, `method` and `varparam` of `holder` and `string`, and
every function value
that is given the view, whatever the function behind it does (it is not
known). It is accepted when a function or a method that can be read only
reads, and for `int`. An accepted cell is built and run under valgrind and
must print what the script computes, with no memory error and no leak.

Usage: matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--expect-broken] [--measure]
--expect-broken: for a compiler without the fix; counts the cells that
must be rejected and are accepted, and fails if none is found.
--measure: builds every cell that must be rejected without the checker and
runs it under valgrind: how many read freed memory, stop, or run clean.
(130 of 441 read freed memory when this was written: every `holder` cell
whose loop is over a view, by every route. #2759.)
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

LOOPS = ('fixed', 'bounded', 'list', 'header', 'valview', 'fixedview', 'slice', 'asview',
         'global', 'field')
GIVES = ('fresh', 'val', 'slice')
ROUTES = ('named', 'iface', 'ifaceglobal', 'relay', 'relayslice', 'field', 'element', 'param',
          'relayfield', 'sharedfield', 'helper', 'ifacevar')
DOES = ('replace', 'part', 'method', 'varparam', 'read')
# The change is not an assignment: the view is a `var` parameter, and so the
# view given is a `var` binding. No function value takes one.
VAR_DOES = ('method', 'varparam')
KINDS = ('holder', 'string', 'int')
VALUE_ROUTES = ('field', 'element', 'param', 'relayfield', 'sharedfield')
# The callee is given the array and makes the view: nothing is made here.
ARRAY_ROUTES = ('helper', 'ifacevar')

HOLDER = '''interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    readonly func label() -> String { return self.tag }
}
object Holder {
    var shape: Shape
    init(i: Int) { self.shape = Circle(name(i)) }
    func reset(i: Int) -> Void { self.shape = Circle(name(i)) }
}
func remake(var h: Holder, i: Int) -> Void { h = Holder(i) }
'''

# kind -> (declarations, type, element `i`, read of `s` as a String,
#          does -> statements on the view `m`)
KIND = {
    'holder': (HOLDER, 'Holder', 'Holder({i})', 's.shape.label().upper()',
               {'replace': ['m[0] = Holder(8)', 'm[1] = Holder(9)'],
                'part': ['m[0].shape = Circle(name(8))', 'm[1].shape = Circle(name(9))'],
                'method': ['m[0].reset(8)', 'm[1].reset(9)'],
                'varparam': ['remake(m[0], 8)', 'remake(m[1], 9)'],
                'read': ['println(m[0].shape.label().upper())']}),
    'string': ('', 'String', 'name({i})', 's.upper()',
               {'replace': ['m[0] = name(8)', 'm[1] = name(9)'],
                'read': ['println(m[0].upper())']}),
    'int': ('', 'Int', '{i}', '"{s}"',
            {'replace': ['m[0] = 8', 'm[1] = 9'],
             'read': ['println("{m[0]}")']}),
}


def text(i):
    return f'name number {i} long enough for the heap'


def shown(kind, i):
    return str(i) if kind == 'int' else text(i).upper()


def program(loop, give, route, does, kind):
    """(source, index of the line `func` of the function that loops, output
    of an accepted run), or None for a combination that cannot be written."""
    decls, T, make, read, bodies = KIND[kind]
    if does not in bodies:
        return None
    if loop == 'asview' and give != 'val':
        return None                     # the loop is over the bound view itself
    if loop == 'field' and route == 'element':
        # A view of a field of `self` given to a function value read out of
        # a list is E0378 at the caller of the method (#2689).
        return None
    if route in ARRAY_ROUTES and loop not in ('fixed', 'bounded', 'list', 'global', 'field'):
        return None                     # a view of the array is live: E0370 before this rule
    var = does in VAR_DOES
    if var and (route in VALUE_ROUTES or route == 'relayslice' or give != 'val'):
        return None
    P = 'var m' if var else 'm'
    fn = f'func(ViewMut[{T}]) -> Void'
    body = bodies[does]
    out = ['func name(i: Int) -> String { return "name number {i} long enough for the heap" }']
    out += decls.rstrip('\n').split('\n') if decls else []
    out += [f'func named({P}: ViewMut[{T}]) -> Void {{'] + ['    ' + b for b in body] + ['}']
    if route in ('iface', 'ifaceglobal', 'relay', 'relayslice', 'helper'):
        out += [f'interface Wr {{ func wr({P}: ViewMut[{T}]) -> Void }}',
                'object W impl Wr {', '    var n: Int', '    init() { self.n = 0 }',
                f'    func wr({P}: ViewMut[{T}]) -> Void {{'] + ['        ' + b for b in body] + \
               ['    }', '}',
                # A second implementation, which only reads: the call is any of them.
                'object Quiet impl Wr {', '    var n: Int', '    init() { self.n = 0 }',
                f'    func wr({P}: ViewMut[{T}]) -> Void {{ self.n = self.n + m.len() }}', '}']
    if route == 'ifaceglobal':
        out += ['var gw: Wr = W()']
    if route == 'relay':
        out += [f'func relay(var w: Wr, {P}: ViewMut[{T}]) -> Void {{ w.wr(m) }}']
    if route == 'relayslice':
        out += [f'func relay(var w: Wr, m: ViewMut[{T}]) -> Void {{ w.wr(m.slice(0, 2)) }}']
    if route in ('field', 'relayfield', 'sharedfield'):
        out += ['object FH {', f'    val f: {fn}', '}']
    if route == 'relayfield':
        out += [f'func relay(fh: FH, m: ViewMut[{T}]) -> Void {{ fh.f(m) }}']

    elems = ', '.join(make.format(i=i) for i in (1, 2))
    ARRAY = {'fixed': f'[{T}; 2]', 'bounded': f'[{T}; <=4]', 'list': f'[{T}]',
             'global': f'[{T}; 2]', 'field': f'[{T}; 2]'}.get(loop)
    if route == 'helper':
        out += [f'func help(var w: Wr, var xs: {ARRAY}) -> Void {{ ' +
                ('var v = xs.view_mut()\n    w.wr(v) }' if var else 'w.wr(xs.view_mut()) }')]
    if route == 'ifacevar':
        out += [f'interface Wl {{ func wl(var xs: {ARRAY}) -> Void }}',
                'object Remake impl Wl {', '    var n: Int', '    init() { self.n = 0 }',
                f'    func wl(var xs: {ARRAY}) -> Void {{ ' +
                ('var v = xs.view_mut()\n        named(v) }' if var else
                 'named(xs.view_mut()) }'), '}',
                'object QuietL impl Wl {', '    var n: Int', '    init() { self.n = 0 }',
                f'    func wl(var xs: {ARRAY}) -> Void {{ self.n = self.n + xs.len() }}', '}']
    array = {'fixed': f'[{T}; 2]', 'bounded': f'[{T}; <=4]', 'list': f'[{T}]', 'header': f'[{T}]',
             'valview': f'[{T}]', 'fixedview': f'[{T}; 2]', 'slice': f'[{T}; 2]',
             'asview': f'[{T}; 2]', 'global': f'[{T}; 2]', 'field': f'[{T}; 2]'}[loop]
    xs = 'self.items' if loop == 'field' else 'gys' if loop == 'global' else 'ys'
    if loop == 'global':
        out += [f'var gys: {array} = [{elems}]']
    pre = []
    if loop not in ('global', 'field'):
        pre += [f'var ys: {array} = [{elems}]']
    if route in ('iface', 'relay', 'relayslice', 'helper'):
        pre += ['var w: Wr = W()']
    if route == 'ifacevar':
        pre += ['var wl: Wl = Remake()']
    if route == 'sharedfield':
        pre += ['val sh = shared FH(named)']
    if route in ('field', 'relayfield'):
        pre += ['val fh = FH(named)']
    if route == 'element':
        pre += [f'val fs: [{fn}] = [named]']
    if give == 'val':
        pre += [f'{"var" if var else "val"} m = {xs}.view_mut()']
    if loop in ('valview', 'fixedview'):
        pre += [f'val v = {xs}.view()']
    header = {'header': f'{xs}.view()', 'valview': 'v', 'fixedview': 'v',
              'slice': f'{xs}.view().slice(0, 2)', 'asview': 'm.as_view()'}.get(loop, xs)
    view = {'fresh': f'{xs}.view_mut()', 'val': 'm', 'slice': f'{xs}.view_mut().slice(0, 2)'}[give]
    call = {'named': f'named({view})', 'iface': f'w.wr({view})', 'ifaceglobal': f'gw.wr({view})',
            'relay': f'relay(w, {view})', 'relayslice': f'relay(w, {view})',
            'field': f'fh.f({view})', 'element': f'fs[0]({view})', 'param': f'f({view})',
            'relayfield': f'relay(fh, {view})', 'sharedfield': f'sh.f({view})',
            'helper': f'help(w, {xs})', 'ifacevar': f'wl.wl({xs})'}[route]
    loop_lines = pre + [f'for s in {header} {{', f'    {call}', f'    println({read})', '}']
    param = f'f: {fn}' if route == 'param' else ''
    arg = 'named' if route == 'param' else ''
    if loop == 'field':
        out += ['object Crate {', f'    var items: {array}',
                f'    init() {{ self.items = [{elems}] }}']
        out = '\n'.join(out).split('\n')
        marker = len(out)
        out += [f'    func run({param}) -> Void {{'] + ['        ' + l for l in loop_lines] + \
               ['    }', '}', 'func main() {', '    var b = Crate()', f'    b.run({arg})', '}']
    else:
        out = '\n'.join(out).split('\n')
        marker = len(out)
        out += [f'func run({param}) -> Void {{'] + ['    ' + l for l in loop_lines] + \
               ['}', 'func main() {', f'    run({arg})', '}']
    # What an accepted run prints: both rounds, each after the call. The
    # variable is the element as the round found it; a loop over an array
    # of fixed size or a bounded vector itself walks a copy of the array, so
    # its second round finds the element as it was before the loop.
    lines = []
    now = [1, 2]
    copied = loop in ('fixed', 'bounded', 'global', 'field')
    for r in range(2):
        found = now[r]
        if does == 'read':
            lines.append(shown(kind, now[0]))
        elif not copied:
            now = [8, 9]
        lines.append(shown(kind, found))
    return '\n'.join(out) + '\n', marker, '\n'.join(lines) + '\n'


def rejected(loop, give, route, does, kind):
    if kind == 'int':
        return False
    return does != 'read' or route in VALUE_ROUTES


def cells():
    seen = []
    for loop in LOOPS:
        for route in ROUTES:
            for does in DOES:
                give = 'val' if loop == 'asview' or does in VAR_DOES else 'fresh'
                seen.append((loop, give, route, does, 'holder'))
            for give in ('val', 'slice'):
                if route in ('iface', 'field', 'sharedfield') and loop != 'asview':
                    seen.append((loop, give, route, 'replace', 'holder'))
            for kind in ('string', 'int'):
                if route in ('iface', 'field'):
                    seen.append((loop, 'val' if loop == 'asview' else 'fresh', route, 'replace',
                                 kind))
    return seen


def run(cmd, cwd=None, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, '', 'timeout'


def codes(err):
    found = set()
    for line in err.split('\n'):
        if line.startswith('error[') or line.startswith('warning['):
            if line.startswith('error['):
                found.add(line[6:line.index(']')])
    return found


def valgrind(exe, cwd):
    return run(['valgrind', '--quiet', '--error-exitcode=97', '--leak-check=full',
                '--errors-for-leak-kinds=definite,indirect', exe], cwd=cwd, timeout=600)


def one(args, cell, root):
    name = '_'.join(cell)
    made = program(*cell)
    if made is None:
        return name, 'none', ''
    src, marker, expect = made
    d = os.path.join(root, name)
    os.makedirs(d, exist_ok=True)
    plain = os.path.join(d, 'main.iron')
    marked = os.path.join(d, 'marked.iron')
    lines = src.split('\n')
    with open(plain, 'w') as f:
        f.write(src)
    with open(marked, 'w') as f:
        f.write('\n'.join(lines[:marker] + ['//iron:borrow'] + lines[marker:]))
    want = rejected(*cell)
    verdicts = []
    for mode, path in (('--borrow-check=on', plain), ('--borrow-check=strict', plain),
                       (None, marked)):
        rc, _, err = run([args.ironc, 'check', '--borrow-check=off'] + ([mode] if mode else []) + [path])
        got = codes(err)
        if rc == 0 and not got:
            verdicts.append('accept')
        elif got == {'E0377'}:
            verdicts.append('reject')
        else:
            return name, 'fail', f'{mode or "default"}: exit {rc}\n{err[-1500:]}'
    if len(set(verdicts)) != 1:
        return name, 'fail', f'the three modes disagree: {verdicts}'
    if args.expect_broken:
        return name, 'hole' if want and verdicts[0] == 'accept' else 'ok', ''
    if verdicts[0] != ('reject' if want else 'accept'):
        return name, 'fail', f'{verdicts[0]}ed, expected {"reject" if want else "accept"}'
    if want and not args.measure:
        return name, 'reject', ''
    if args.no_valgrind and not args.measure:
        return name, 'accept', ''
    # Accepted: it runs clean. Measured: built as a build without the checker, which
    # reads no hint in this file.
    exe = os.path.join(d, 'prog')
    rc, _, err = run([args.ironc, 'build', '--borrow-check=off', plain, '-o', exe], cwd=d)
    if rc != 0:
        return name, 'fail', f'build: exit {rc}\n{err[-1500:]}'
    rc, out, err = valgrind(exe, d)
    if want:
        if 'Invalid read' in err or 'Invalid write' in err or 'Invalid free' in err:
            return name, 'measure-invalid', ''
        if rc == 97:
            return name, 'measure-leak', ''
        return name, 'measure-clean' if rc == 0 else 'measure-stop', ''
    if rc != 0 or out != expect:
        return name, 'fail', f'run: exit {rc}\nstdout:\n{out}\nexpected:\n{expect}\n{err[-1500:]}'
    return name, 'accept', ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only')
    ap.add_argument('--keep')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    ap.add_argument('--measure', action='store_true')
    args = ap.parse_args()
    args.ironc = os.path.abspath(args.ironc)
    if not shutil.which('valgrind'):
        if args.measure:
            print('view_mut_given SKIPPED: no valgrind')
            return 0
        args.no_valgrind = True
    root = os.path.abspath(args.keep) if args.keep else tempfile.mkdtemp(prefix='view_mut_given_')
    os.makedirs(root, exist_ok=True)
    todo = [c for c in cells()
            if program(*c) is not None and (not args.only or args.only in '_'.join(c))]
    counts = {}
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for name, what, why in pool.map(lambda c: one(args, c, root), todo):
            counts[what] = counts.get(what, 0) + 1
            if what == 'fail':
                failed.append((name, why))
            elif what in ('hole', 'measure-invalid', 'measure-stop', 'measure-leak') and \
                    (args.expect_broken or args.measure):
                print(f'{what}: {name}')
    if not args.keep:
        shutil.rmtree(root, ignore_errors=True)
    for name, why in failed:
        print(f'FAIL {name}: {why}')
    summary = ', '.join(f'{k} {v}' for k, v in sorted(counts.items()))
    if args.expect_broken:
        holes = counts.get('hole', 0)
        print(f'view_mut_given: {holes} cells that must be rejected are accepted ({summary})')
        return 0 if holes > 0 and not failed else 1
    if failed:
        print(f'view_mut_given FAILED: {len(failed)} of {len(todo)} ({summary})')
        return 1
    print(f'view_mut_given OK: {len(todo)} cells ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
