#!/usr/bin/env python3
"""A pointer a method makes into `self` is good for as long as the storage of
the receiver is, whatever way the receiver and the method are reached
(#2125, #3069, #2879): every combination of the place the receiver is in, the
code the place belongs to, the way the method is called and what happens to
the place before the pointer is read.

The caller hands a method the generation of its receiver
(docs/dev/POINTER-SAFETY.md, I3). A route on which it handed over none, or
one that ends with the call, stopped a correct program at the read.

  place   conc      an object                 arr, bvec    an element of an array
                                              of fixed size, of a bounded vector
          iface, iarr, ibvec                  the same, of an interface type
          shared, sarr, sbvec, slist, slistf  an object behind a `shared` handle:
                                              in a variable, an array, a bounded
                                              vector, a list, a field of an
                                              element of a list
          shiface, shilist                    a `shared` handle of an interface
          list, ilist                         an element of a growable list, which
                                              is lent for the call alone: stops
  where   local, global, field (of a local object), method (a field of `self`,
          in a method that returns the pointer), imethod (the same, called
          through an interface)
  act     direct    x.cell()
          fwd       a method that returns what another method of `self` returns
          whole     a method that gives `self` to a `var` parameter of its type
          wholei    one that gives it to a `var` parameter of an interface type
          vget      a function with a `var` parameter of the object's type
          iget      a function with a `var` parameter of an interface type
          iget2     one that gives its parameter to another such function
          narrow    one that tests its parameter with `is` first
          keep      a method that keeps the pointer in a global
          ikeep     the same, called on a `var` parameter of an interface type
  change  none      prints the value
          write     the place (or what it is a field of) is assigned: a pointer
                    into an object by value reads the new value, one into an
                    interface value or a shared object whose last handle this
                    was stops
          end       the function the place is in returns: stops

The cells of a place are one program, which runs the one the variable CELL names.
It is built as one source, with the methods in the program, and against the stub and the
archive of a library that has them. A stop must be the panic, after the line
"before". Every cell runs, and every seventh of each program under valgrind as
well (--valgrind-all: each), where no run may have a memory error.

Usage: receiver_gen_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--valgrind-all] [--build one|library] [--list]
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

MESSAGE = 'stale pointer dereference'
SCOPE_MESSAGE = 'dangling stack pointer to frame'

LIBRARY = '''pub object Cell {
    pub var v: Int
    pub var s: String
    pub init(v: Int) {
        self.v = v
        self.s = "a name long enough for the heap: {v}"
    }
}
pub interface Shape {
    func cell() -> *Cell
    func fwd() -> *Cell
    func keep()
    func whole() -> *Cell
    func wholei() -> *Cell
}
var kept: ?*Cell = null
var dead: Cell = Cell(-1)
pub func last() -> *Cell {
    val k = kept
    if k != null { return k }
    return dead
}
pub object Circle impl Shape {
    pub var r: Int
    pub var c: Cell
    pub init(n: Int) {
        self.r = 1
        self.c = Cell(n)
    }
    pub func cell() -> *Cell { return self.c }
    pub func fwd() -> *Cell { return self.cell() }
    pub func keep() { kept = self.c }
    pub func whole() -> *Cell { return vget(self) }
    pub func wholei() -> *Cell { return iget2(self) }
}
pub func vget(var s: Circle) -> *Cell { return s.cell() }
pub func iget(var s: Shape) -> *Cell { return s.cell() }
pub func iget2(var s: Shape) -> *Cell { return iget(s) }
pub func narrow(var s: Shape) -> *Cell {
    if s is Circle { return s.cell() }
    return dead
}
pub func ikeep(var s: Shape) { s.keep() }
'''

APP = '''interface Outer { func get() -> *Cell }
func mk(n: Int) -> Shape { return Circle(n) }
object Crate {
    var h: shared Circle
    init(n: Int) { self.h = shared Circle(n) }
}
func show(p: *Cell) { println("{p.v} {p.s}") }
'''

# type, value for the number {n}, what follows the name, kind
PLACES = {
    'conc': ('Circle', 'Circle({n})', '', 'value'),
    'arr': ('[Circle; 2]', '[Circle(1), Circle({n})]', '[1]', 'value'),
    'bvec': ('[Circle; <=2]', '[Circle(1), Circle({n})]', '[1]', 'value'),
    'iface': ('Shape', 'Circle({n})', '', 'iface'),
    'iarr': ('[Shape; 2]', '[Circle(1), Circle({n})]', '[1]', 'iface'),
    'ibvec': ('[Shape; <=2]', '[Circle(1), Circle({n})]', '[1]', 'iface'),
    'shared': ('shared Circle', 'shared Circle({n})', '', 'shared'),
    'sarr': ('[shared Circle; 2]', '[shared Circle(1), shared Circle({n})]', '[1]', 'shared'),
    'sbvec': ('[shared Circle; <=2]', '[shared Circle(1), shared Circle({n})]', '[1]', 'shared'),
    'slist': ('[shared Circle]', '[shared Circle(1), shared Circle({n})]', '[1]', 'shared'),
    'slistf': ('[Crate]', '[Crate(1), Crate({n})]', '[1].h', 'shared'),
    'shiface': ('shared Shape', 'shared mk({n})', '', 'shared'),
    'shilist': ('[shared Shape]', '[shared mk(1), shared mk({n})]', '[1]', 'shared'),
    'list': ('[Circle]', '[Circle(1), Circle({n})]', '[1]', 'list'),
    'ilist': ('[Shape]', '[Circle(1), Circle({n})]', '[1]', 'list'),
}
WHERES = ('local', 'global', 'field', 'method', 'imethod')
ACTS = {'direct': '{e}.cell()', 'fwd': '{e}.fwd()', 'whole': '{e}.whole()', 'wholei': '{e}.wholei()',
        'vget': 'vget({e})', 'iget': 'iget({e})',
        'iget2': 'iget2({e})', 'narrow': 'narrow({e})', 'keep': '{e}.keep()', 'ikeep': 'ikeep({e})'}
CHANGES = ('none', 'write', 'end')


def text(n):
    return f'{n} a name long enough for the heap: {n}\n'


def cells():
    """(name, declarations, body of the cell's function, what it prints or None: it stops)"""
    out = []
    for place, (typ, value, suffix, kind) in PLACES.items():
        for where in WHERES:
            for act, call in ACTS.items():
                if kind == 'shared' and act not in ('direct', 'fwd', 'whole', 'wholei', 'keep'):
                    continue            # a handle is no `var` argument for the object
                if act == 'vget' and (kind == 'iface' or place == 'ilist'):
                    continue
                for change in CHANGES:
                    if change == 'end' and where == 'global':
                        continue
                    out.append(cell(place, typ, value, suffix, kind, where, act, call, change))
    return out


def cell(place, typ, value, suffix, kind, where, act, call, change):
    name = f'{place}_{where}_{act}_{change}'
    decl, made, target, body = '', '', 'x', []
    inside = where in ('method', 'imethod')
    if inside or where == 'field':
        target = 'o'
    # The statements that leave the pointer in `p`, a value or `last()`.
    source = {'local': 'x', 'global': f'g_{name}', 'field': 'o.x', 'method': 'self.x', 'imethod': 'self.x'}[where]
    expr = call.format(e=source + suffix)
    get = ([expr, 'return last()'] if act in ('keep', 'ikeep') else [f'return {expr}'])
    first, second = value.format(n=2), value.format(n=7)
    if inside:
        decl += (f'object H_{name} impl Outer {{\\n    var x: {typ}\\n    init(n: Int) {{ self.x = {value} }}\\n'
                 .replace('\\n', '\n').replace('{n}', 'n')
                 + '    func get() -> *Cell {\n' + ''.join(f'        {g}\n' for g in get) + '    }\n}\n')
        made = f'var o{": Outer" if where == "imethod" else ""} = H_{name}(2)'
        write = f'o = H_{name}(7)'
        use = 'val p = o.get()'
    else:
        if where == 'field':
            decl += (f'object H_{name} {{\n    var x: {typ}\n    init(n: Int) {{ self.x = '
                     + value.replace('{n}', 'n') + ' }\n}\n')
            made, write = f'var o = H_{name}(2)', f'o.x = {second}'
        elif where == 'global':
            decl += f'var g_{name}: {typ} = {first}\n'
            write = f'g_{name} = {second}'
        else:
            made, write = f'var x: {typ} = {first}', f'x = {second}'
        if act in ('keep', 'ikeep'):
            use = f'{expr}\n    val p = last()'
        else:
            use = f'val p = {expr}'
    if made:
        body.append(made)
    body.append(use)
    if change == 'end':
        decl += f'func in_{name}() -> *Cell {{\n    ' + '\n    '.join(body + ['return p']) + '\n}\n'
        body = [f'val p = in_{name}()', 'println("before")']
    else:
        body.append('println("before")')
        if change == 'write':
            body.append(write)
    body.append('show(p)')
    if kind == 'list' or change == 'end':
        want = None
    elif change == 'none':
        want = text(2)
    else:
        want = text(7) if kind == 'value' and where != 'imethod' else None
    return name, decl, body, want


def program(chosen):
    out = [APP]
    for name, decl, body, _ in chosen:
        out.append(decl)
        out.append(f'func run_{name}() {{\n' + ''.join(f'    {b}\n' for b in body) + '}\n')
    out.append('func main() {\n    val name = OS.env_or("CELL", "")\n')
    out += [f'    if name == "{name}" {{ run_{name}() }}\n' for name, _, _, _ in chosen]
    out.append('}\n')
    return ''.join(out)


def build_library(ironc, work):
    """What the compiler said, when the library does not build."""
    lib = os.path.join(work, 'lib')
    os.makedirs(os.path.join(lib, 'src'), exist_ok=True)
    with open(os.path.join(lib, 'iron.toml'), 'w') as fh:
        fh.write('[package]\nname = "wares"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(lib, 'src', 'lib.iron'), 'w') as fh:
        fh.write(LIBRARY)
    env = dict(os.environ, PATH=os.path.dirname(ironc) + os.pathsep + os.environ.get('PATH', ''))
    made = subprocess.run([os.path.join(os.path.dirname(ironc), 'iron'), 'build', '--borrow-check=off'],
                          capture_output=True, text=True, timeout=300, cwd=lib, env=env)
    if made.returncode != 0 or not os.path.exists(os.path.join(lib, 'target', 'wares.iron-stub')):
        return made.stdout + made.stderr or 'no stub'
    return ''


def build(ironc, work, how, place, chosen, extra):
    """The path of the program with the cells of one place, or None and what
    the compiler said."""
    home = os.path.join(work, how, place)
    lib = os.path.join(work, 'lib')
    os.makedirs(home, exist_ok=True)
    exe = os.path.join(home, 'cells.bin')
    app = 'import os\n' + program(chosen)
    env = dict(os.environ, PATH=os.path.dirname(ironc) + os.pathsep + os.environ.get('PATH', ''))
    if how == 'one':
        with open(os.path.join(home, 'cells.iron'), 'w') as fh:
            fh.write('import os\n' + LIBRARY + program(chosen))
        cmd = [ironc, 'build', '--borrow-check=off', *extra, 'cells.iron', '-o', exe]
    else:
        stub = os.path.join(lib, 'target', 'wares.iron-stub')
        with open(stub) as fh:
            stub_text = fh.read()
        with open(os.path.join(home, 'package.iron'), 'w') as fh:
            fh.write(f'-- @file: "wares.iron-stub" @line: 1 @lines: {len(stub_text.splitlines())}\n'
                     + stub_text + '-- @file: "cells.iron" @line: 1\n' + app)
        cmd = [ironc, 'build', '--borrow-check=off', *extra, '--packed-source', 'package.iron', '-L' + os.path.join(lib, 'target'),
               '-lwares', '-o', exe]
    made = subprocess.run(cmd, capture_output=True, text=True, timeout=600, cwd=home, env=env)
    if made.returncode != 0 or not os.path.exists(exe):
        return None, made.stdout + made.stderr
    return exe, ''


def run(exe, name, want, valgrind):
    """None when the cell does what it should, or what it did."""
    cmd = (['valgrind', '-q', '--error-exitcode=77'] if valgrind else []) + [exe]
    got = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=dict(os.environ, CELL=name))
    memory = any(line.startswith('==') and 'Process terminating' not in line and
                 ('Invalid' in line or 'uninitialised' in line) for line in got.stderr.splitlines())
    if want is None:
        good = (got.returncode in (134, -6) and got.stdout == 'before\n' and
                (MESSAGE in got.stderr or SCOPE_MESSAGE in got.stderr))
    else:
        good = got.returncode == 0 and got.stdout == 'before\n' + want
    if good and not memory:
        return None
    return f'exit {got.returncode}, printed {got.stdout!r}, wanted {want!r}: {got.stderr[:300]!r}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--valgrind-all', action='store_true')
    ap.add_argument('--build', choices=('one', 'library'))
    ap.add_argument('--flag', action='append', default=[], help='a flag for the build of the program')
    ap.add_argument('--list', action='store_true')
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    chosen = [c for c in cells() if args.only in c[0]]
    if args.list:
        print('\n'.join(c[0] for c in chosen))
        return 0
    valgrind = not args.no_valgrind and shutil.which('valgrind') is not None
    work = os.path.abspath(args.keep) if args.keep else tempfile.mkdtemp(prefix='receiver_gen_')
    failed, ran = [], 0
    try:
        hows = (args.build,) if args.build else ('one', 'library')
        said = build_library(ironc, work) if 'library' in hows else ''
        if said:
            print(f'FAIL: the library does not build\n{said[:3000]}')
            return 1
        jobs = [(how, place, [c for c in chosen if c[0].startswith(place + '_')])
                for place in PLACES for how in hows]

        def one_program(job):
            how, place, part = job
            if not part:
                return []
            exe, said = build(ironc, work, how, place, part, args.flag)
            if not exe:
                at = max(said.find('error'), 0)
                return [(how, place, 'does not build: ' + said[at:at + 3000])]
            return [(how, c[0], run(exe, c[0], c[3], valgrind and (args.valgrind_all or i % 7 == 0)))
                    for i, c in enumerate(part)]
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for got in pool.map(one_program, jobs):
                ran += len(got)
                failed += [g for g in got if g[2]]
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
    for how, name, why in failed:
        print(f'FAIL {how} {name}: {why}')
    stops = sum(c[3] is None for c in chosen)
    print(f'{len(chosen)} cells ({len(chosen) - stops} run, {stops} stop), {ran} runs, {len(failed)} failed'
          + ('' if valgrind else ', without valgrind'))
    if failed or not chosen:
        return 1
    print('receiver_gen_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
