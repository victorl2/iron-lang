#!/usr/bin/env python3
"""An object that is assigned through a `var` parameter of an interface type
(#3823). The object lies where the caller keeps it, and what is assigned is
written there by a function of the interface: views, pointers and calls that
use the old object must be asked for as they are where the place is assigned by
its name or through a `var` parameter of the type of the object.

  part    what of the object is in use while it is assigned
          ints      a view of a bounded vector of numbers
          inner     the same in an object in the object
          texts     a view of a bounded vector of Strings
          text      the bytes of a short String
          element   a pointer to an element of a bounded vector
          option    a pointer to the value of an optional
          receiver  a method of an interface value in the object runs
          fixed     a view of an array of fixed size, which reads what is there
  value   short     the new object has less in it (`option`: null)
          same      it has as much
          other     it is of another type (for a place of the interface type)
  place   global, field, element (of a list), bounded (an element of a bounded
          vector), columns (an element of a list with `layout: soa`), beside
          (a global, in a program with such a list), handle (a field behind a `shared` handle); and of the
          interface type itself: iface (a global) and ifaces (an element of
          a list), used by a method of the object that runs or a pointer that
          one returned, and arm (a global), which an arm of a type match
          reads and keeps
  route   var       `func put(var to: Sh) { to = ... }`
          forward   the parameter is given on to another `var` parameter
          captured  a lambda that captured the parameter assigns it
          object    a `var` parameter of the type of the object, or for a
                    place of the interface type the assignment of it by its
                    name: the twin the other routes must agree with
  size    small     the interface value keeps the object in its own bytes
          large     it keeps it behind a pointer (not for every place: the
                    object itself lies there as a small one does)

A function value makes the assignment, which no rule of the checker follows, so
the program must stop by itself, before the old object is read again, exactly
where that object is not there any more. One program per place and size holds
all its cells and is run once for each, under valgrind.

Usage: iface_var_assign_matrix.py IRONC [--jobs N] [--only TEXT] [--keep DIR]
       [--flag BUILD_FLAG] [--part K/N] [--expect-broken]
--expect-broken: for a compiler without the fix; fails if every cell passes.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

VIEW = 'value changed while a view of it is in use'
STALE = 'stale pointer dereference'
PINNED = 'an interface value was replaced while'

# part: (fields, the object at first, {value: (the new one, what stops the
#        program or what is read then)}, what is read at first,
#        the statements that take the part of {p}, the reading)
INTS = 'println(ints(v))'
PARTS = {
    'ints': ('val xs: [Int; <=3]', '[1, 2, 3]',
             {'short': ('[9]', VIEW), 'same': ('[7, 8, 9]', '7 8 9 ')}, '1 2 3 ',
             'val v = {p}.xs.view()', INTS),
    'inner': ('val few: Few', 'Few([1, 2, 3])',
              {'short': ('Few([9])', VIEW), 'same': ('Few([7, 8, 9])', '7 8 9 ')}, '1 2 3 ',
              'val v = {p}.few.xs.view()', INTS),
    'texts': ('val xs: [String; <=3]', '[s(1), s(2)]',
              {'short': ('[s(9)]', VIEW), 'same': ('[s(8), s(9)]', VIEW)}, 's2',
              'val v = {p}.xs.view()', 'println(v[1])'),
    'text': ('val name: String', 's(1)',
             {'short': ('""', VIEW), 'same': ('s(9)', VIEW)}, 's1',
             'val v = {p}.name.bytes()', 'println(v.to_string())'),
    'element': ('val parts: [Part; <=3]', '[Part(1), Part(2)]',
                {'short': ('[Part(9)]', STALE), 'same': ('[Part(8), Part(9)]', '9')}, '2',
                'val q: *Part = {p}.parts[1]', 'println("{q.n}")'),
    'option': ('val part: Part?', 'Part(1)',
               {'short': ('null', STALE), 'same': ('Part(9)', '9')}, '1', None, None),
    'receiver': ('val sub: Named', 'Loud(1)',
                 {'short': ('Quiet(9, 9)', PINNED), 'same': ('Loud(9)', PINNED)}, '1', '{p}.sub.show(f)', None),
    'fixed': ('val xs: [Int; 3]', '[1, 2, 3]', {'same': ('[7, 8, 9]', '7 8 9 ')}, '1 2 3 ',
              'val v = {p}.xs.view()', INTS),
}
# place: (the global, the path of the object in it)
PLACES = {
    'global': ('var g_{t}: {t} = {new}', 'g_{t}'),
    'field': ('object W{t} {{\n    var a: {t}\n    init() {{ self.a = {new} }}\n}}\nvar g_{t}: W{t} = W{t}()', 'g_{t}.a'),
    'element': ('var g_{t}: [{t}] = [{new}, {new}]', 'g_{t}[1]'),
    'bounded': ('var g_{t}: [{t}; <=2] = [{new}, {new}]', 'g_{t}[1]'),
    'columns': ('var g_{t}: [{t}, layout: soa] = [{new}, {new}]', 'g_{t}[1]'),
    'beside': ('var c_{t}: [{t}, layout: soa] = [{new}]\nvar g_{t}: {t} = {new}', 'g_{t}'),
    'handle': ('object W{t} {{\n    var a: {t}\n    init() {{ self.a = {new} }}\n}}\nvar g_{t}: shared W{t} = shared W{t}()', 'g_{t}.a'),
    'iface': ('var g_{t}: {i} = {new}', 'g_{t}'),
    'ifaces': ('var g_{t}: [{i}] = [{new}, {new}]', 'g_{t}[1]'),
    'arm': ('var g_{t}: {i} = {new}', 'g_{t}'),
}
OF_IFACE = ('iface', 'ifaces', 'arm')
ROUTES = ('var', 'forward', 'captured', 'object')

HEAD = '''import os
interface Sh { readonly func num() -> Int }
interface Named { func show(f: func() -> Void) }
object Tiny impl Sh {
    val n: Int
    readonly func num() -> Int { return self.n }
}
object Loud impl Named {
    val n: Int
    func show(f: func() -> Void) {
        println("{self.n}")
        f()
        println("{self.n}")
    }
}
object Quiet impl Named {
    val a: Int
    val b: Int
    func show(f: func() -> Void) { f() }
}
object Few { val xs: [Int; <=3] }
object Part { val n: Int }
func s(i: Int) -> String { return "s{i}" }
func ints(v: View[Int]) -> String {
    var out = ""
    for x in v { out = "{out}{x} " }
    return out
}
func num(s: Sh) -> Int { return s.num() }
func run(f: func() -> Void) { f() }
var tiny: Tiny = Tiny(1)
'''


def program(place, size):
    out, calls, cells = [HEAD], [], []
    pads = 12 if size == 'large' else 0
    for part, (field, first, values, before, take, read) in PARTS.items():
        t = 'T' + part
        pad = ''.join(f'    val p{i}: Int\n' for i in range(pads))

        def make(v):
            return f'{t}({v}{", 0" * pads})'
        if part == 'option':
            body = """if {p}.part != null {
        val q: *Part = {p}.part
        println("{q.n}")
        f()
        println("{q.n}")
    }"""
        else:
            body = take + (f'\n    {read}\n    f()\n    {read}' if read else '')
        method = '    func hold(f: func() -> Void) {\n    ' + body.replace('{p}', 'self') + '\n    }\n'
        i = 'Sh'
        if (place, part) in (('arm', 'receiver'), ('ifaces', 'element')):
            # (An arm changes nothing, and a pointer into a row of such a list
            # is lent for the call that made it.)
            continue
        if place in OF_IFACE:
            # An interface of its own, whose other implementor is a small one.
            i = f'S{part}'
            sig = 'hold(f: func() -> Void)'
            if part == 'element':
                sig, method = 'look() -> *Part', '    func look() -> *Part { return self.parts[1] }\n'
            out.append(f'interface {i} {{ func {sig} }}\n'
                       f'object F{part} impl {i} {{\n    {field}\n{method}}}')
            if place == 'arm':
                body = 'match {p} {\n        ' + t + '(c) -> {\n    ' + body.replace('{p}', 'c') + '\n    }\n' \
                       '        else -> {}\n    }'
            elif part == 'element':
                body = f'val q = {{p}}.look()\n    {read}\n    f()\n    {read}'
            else:
                body = '{p}.hold(f)'
        # What the language lets only a method do: narrow a field wherever the
        # object is, view a part of it behind a handle, point into a list.
        elif part == 'option' or place == 'handle' or (place, part) in (('element', 'element'), ('columns', 'element')):
            body = '{p}.hold(f)'
        num = '' if place in OF_IFACE else '    readonly func num() -> Int { return 2 }\n'
        out.append(f'object {t} impl {i} {{\n    {field}\n{pad}{num}{method}}}')
        decl, path = PLACES[place]
        path = path.format(t=t)
        out.append(decl.format(t=t, i=i, new=make(first)))
        out.append(f'func hold_{part}(f: func() -> Void) {{\n    {body.replace("{p}", path)}\n}}')
        news = {v: (make(new), then) for v, (new, then) in values.items()}
        if place in OF_IFACE:
            new, then = values.get('short', values['same'])
            news['other'] = (f'F{part}({new})', then)
            if place == 'arm':
                news = {v: (new, before) for v, (new, _) in news.items()}
            else:
                # A pointer into an interface value ends with any assignment.
                news = {v: (new, STALE if part == 'element' else PINNED) for v, (new, _) in news.items()}
        for value, (new, then) in news.items():
            for route in ROUTES:
                n = f'{part}_{value}_{route}'
                typ = t if route == 'object' else i
                write = f'to = {new}'
                if route == 'captured':
                    write = f'run(func() {{ {write} }})'
                if route == 'forward':
                    out.append(f'func to_{n}(var to: {typ}) {{ {write} }}')
                    write = f'to_{n}(to)'
                if route == 'object' and place in OF_IFACE:
                    out.append(f'func change_{n}() {{ {path} = {new} }}')
                else:
                    out.append(f'func put_{n}(var to: {typ}) {{ {write} }}')
                    out.append(f'func change_{n}() {{ put_{n}({path}) }}')
                calls.append(f'    if which == "{len(cells)}" {{\n'
                             f'        val hs: [func(func() -> Void) -> Void] = [hold_{part}]\n'
                             f'        hs[0](change_{n})\n    }}')
                stop = then
                if place == 'ifaces' and route == 'object' and value in values:
                    # The row of the object is written, and only a part that
                    # is gone minds.
                    stop = values[value][1]
                cells.append((f'{place}_{size}_{n}', before, stop))
    out.append('func main() {\n    val which = OS.env_or("CELL", "")\n    if num(tiny) != 1 { return }\n'
               + '\n'.join(calls) + '\n}\n')
    return '\n'.join(out), cells


def build(job):
    ironc, work, place, size, flags = job
    src, cells = program(place, size)
    path = os.path.join(work, f'{place}_{size}.iron')
    with open(path, 'w') as fh:
        fh.write(src)
    exe = path[:-5] + '.bin'
    r = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe] + flags,
                       capture_output=True, text=True, timeout=400, cwd=work, env=dict(os.environ, IRON_OFFLINE='1'))
    return f'{place}_{size}', exe, cells, None if r.returncode == 0 else (r.stdout + r.stderr)[:3000]


def run_one(job):
    exe, index, name, before, then = job
    r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', exe], capture_output=True, text=True,
                       timeout=300, env=dict(os.environ, CELL=str(index)))
    memory = re.search(r'Invalid (read|write|free)|uninitialised', r.stderr)
    if then in (VIEW, STALE, PINNED):
        # (The view of a method that runs is asked for first, by some routes.)
        said = then in r.stderr or (then == PINNED and '_iface_' in f'_{name}' and VIEW in r.stderr)
        good = r.returncode != 0 and said and r.stdout == before + '\n'
    else:
        good = r.returncode == 0 and r.stdout == f'{before}\n{then}\n'
    return name, good and not memory, f'expected {then!r}, exit {r.returncode}: {r.stdout!r} {r.stderr[:400]!r}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--flag', action='append', default=[], help='given to `ironc build` (--flag=--release)')
    ap.add_argument('--part', default='0/1')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    if shutil.which('valgrind') is None:
        print('iface_var_assign_matrix SKIPPED (no valgrind)')
        return 0
    work = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp(prefix='iface_var_assign_')
    os.makedirs(work, exist_ok=True)
    failed, jobs = [], []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        programs = [(os.path.abspath(a.ironc), work, p, z, a.flag) for p in PLACES for z in ('small', 'large')
                    if (z == 'small' or p in ('global', *OF_IFACE)) and
                    (a.only.startswith(f'{p}_{z}') or not a.only.startswith(tuple(f'{q}_' for q in PLACES)))]
        k, n = (int(x) for x in a.part.split('/'))
        programs = programs[k::n]
        for name, exe, cells, error in pool.map(build, programs):
            if error:
                failed.append((name, 'does not build: ' + error))
                continue
            jobs += [(exe, i, *c) for i, c in enumerate(cells) if a.only in c[0]]
        for name, good, detail in pool.map(run_one, jobs):
            if not good:
                failed.append((name, detail))
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for name, detail in failed:
        print(f'FAIL {name}: {detail}')
    print(f'iface_var_assign_matrix: {len(jobs)} cells, {len(failed)} failed')
    if a.expect_broken:
        return 0 if jobs and failed else 1
    if not a.only and len(jobs) < 800 // n:
        print('iface_var_assign_matrix FAILED: cells are missing')
        return 1
    return 1 if failed or not jobs else 0


if __name__ == '__main__':
    sys.exit(main())
