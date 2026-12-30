#!/usr/bin/env python3
"""A view read after a function of a library changed what it is of, with the
library read through its stub (#2966).

The stub states place by place what each function changes
(`//iron:changes`), and the rule of a view reads it: a check of the program
against the stub gives the verdict that the same program gives with the
library's source in it. Until then a function that replaced a part of an
element of a `var` parameter ended no view, in every mode.

  d_*  a view the program holds itself across the call
  l_*  a view in a list of a value given by value, held by the callee
  r_*  a view of a String of an element

MORE lists what the stub rejects and the source does not (none since #1770).
Each rejected program is built with `--no-borrow-check` and
must fail when it runs (an invalid read, or a stop), where valgrind is
installed, but for the few NO_READ and NOT_BUILT name; those of COPIED must
run clean.

Usage: stub.py BUILD_DIR [-j N]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIB = '''pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub object El {
    pub var items: [String]
    pub var rec: String
    pub init(i: Int) {
        self.items = [name(i)]
        self.rec = name(i)
    }
    pub func fix() { self.items[0] = name(9) }
    pub func more() { self.items.push(name(9)) }
}
pub object Crate {
    pub var els: [El]
    pub var n: Int
    pub init() {
        self.els = [El(1), El(2)]
        self.n = 0
    }
}
pub interface Fixer { readonly func fixit() }
pub object F1 impl Fixer {
    pub var n: Int
    pub init() { self.n = 0 }
    pub readonly func fixit() { gbox.els[0].items[0] = name(7) }
}
pub var gbox: Crate = Crate()
pub var gtext: String = name(6)
pub func fixone(var e: El) { e.fix() }
pub func moreof(var r: [El]) { r[0].more() }
pub func pushin(var r: [El]) { r[0].items.push(name(3)) }
pub func popin(var r: [El]) { val x = r[0].items.pop() }
pub func setrec(var r: [El]) { r[0].rec = name(3) }
pub func setn(var b: Crate) { b.n = b.n + 1 }
pub func setone(var b: Crate) { b.els[0].items[0] = name(3) }
pub func gset() { gbox.els[0].items[0] = name(3) }
pub func gn() { gbox.n = gbox.n + 1 }
pub func gpush() { gbox.els.push(El(3)) }
pub func gels() { gbox.els = [El(8)] }
pub func gtxt() { gtext = name(4) }
pub func settext(var s: String) { s = name(5) }
pub func gfix(f: Fixer) { f.fixit() }
'''
# More places than a stub lists: `//iron:changes all`.
MANY = ''.join(f'pub var w{i}: [Int] = [{i}]\n' for i in range(70)) + \
    'pub func many(var b: Crate) {\n' + \
    ''.join(f'    w{i}.push(1)\n' for i in range(70)) + \
    '    b.els[0].items[0] = name(3)\n    gbox.els[0].items[0] = name(4)\n}\n'

ROWS = 'var rows: [El] = [El(1), El(2)]\n'
BOX = 'var bx: Crate = Crate()\n'

# name: (declarations, what `ch` does, the view, the value given, its view, verdict)
REJECT, ACCEPT = 'E0377', 'ok'
CASES = {}


def direct(name, decl, change, view, want):
    CASES[name if name.startswith('r_') else 'd_' + name] = (
        f'{decl}func ch() {{ {change} }}\nfunc main() {{\n    val b = {view}\n    ch()\n'
        '    println(b.to_string())\n}\n', want)


def lent(name, decl, change, typ, view, arg, want):
    CASES['l_' + name] = (
        f'{decl}func ch() {{ {change} }}\nfunc use(e: {typ}) {{\n    val b = {view}\n    ch()\n'
        f'    println(b.to_string())\n}}\nfunc main() {{ use({arg}) }}\n', want)


# change of `rows`: verdict of the view of an item (direct, lent), of `rec`
for name, change, d, l, r in (
        ('fix', 'fixone(rows[0])', REJECT, REJECT, ACCEPT),
        ('meth', 'rows[0].fix()', REJECT, REJECT, ACCEPT),
        ('more', 'moreof(rows)', REJECT, ACCEPT, ACCEPT),
        ('meth_more', 'rows[0].more()', REJECT, ACCEPT, ACCEPT),
        ('pushin', 'pushin(rows)', REJECT, ACCEPT, ACCEPT),
        ('popin', 'popin(rows)', REJECT, ACCEPT, ACCEPT),
        ('setrec', 'setrec(rows)', ACCEPT, ACCEPT, REJECT)):
    direct(name, ROWS, change, 'rows[0].items[0].bytes()', d)
    lent(name, ROWS, change, 'El', 'e.items[0].bytes()', 'rows[0]', l)
    direct('r_' + name, ROWS, change, 'rows[0].rec.bytes()', r)
for name, change, d, l in (('setn', 'setn(bx)', ACCEPT, ACCEPT),
                           ('setone', 'setone(bx)', REJECT, REJECT),
                           ('many', 'many(bx)', REJECT, REJECT)):
    direct(name, BOX, change, 'bx.els[0].items[0].bytes()', d)
    lent(name, BOX, change, 'Crate', 'e.els[0].items[0].bytes()', 'bx', l)
for name, change, d, l in (('gset', 'gset()', REJECT, REJECT), ('gn', 'gn()', ACCEPT, ACCEPT),
                           ('gpush', 'gpush()', ACCEPT, ACCEPT), ('gels', 'gels()', REJECT, ACCEPT),
                           ('gfix', 'gfix(F1())', REJECT, REJECT),
                           ('gmany', 'many(bx)', REJECT, REJECT),
                           ('fixit', 'F1().fixit()', REJECT, REJECT)):
    decl = BOX if name == 'gmany' else ''
    direct(name, decl, change, 'gbox.els[0].items[0].bytes()', d)
    lent(name, decl, change, 'Crate', 'e.els[0].items[0].bytes()', 'gbox', l)
direct('gtxt', '', 'gtxt()', 'gtext.bytes()', REJECT)
direct('settext', 'var tt: String = name(1)\n', 'settext(tt)', 'tt.bytes()', REJECT)
direct('settext_in', ROWS, 'settext(rows[0].items[0])', 'rows[0].items[0].bytes()', REJECT)

# Rejected with the source too, and right to run here: a list that grows
# moves the bytes of a short String and leaves those of a long one.
NO_READ = {'d_more', 'd_meth_more', 'd_pushin'}
# Rejected with the source too, and right to run here: neither side of the
# library boundary sees whether the other takes a lock, so the value is
# given as a copy and the view is of the callee's own (#3098). Built from
# one source, where nothing takes a lock, each stops (#2876).
COPIED = {'l_fix', 'l_meth', 'l_setone', 'l_many', 'l_gset', 'l_gmany', 'l_fixit'}
# The C of a call that converts an implementor to an interface of the library
# does not compile against the stub (#1656): checked and not built.
NOT_BUILT = {'d_gfix', 'l_gfix'}
# Rejected against the stub alone.
MORE = set()


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors='replace', timeout=300, **kw)


def verdict(p):
    codes = set(re.findall(r'error\[(E\d+)\]', p.stdout))
    if p.returncode == 0 and not codes:
        return ACCEPT
    return ','.join(sorted(codes)) or f'exit {p.returncode}: {p.stdout[-300:]}'


def main():
    build = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    ironc = os.path.join(build, 'ironc')
    env = dict(os.environ, PATH=build + os.pathsep + os.environ['PATH'])
    valgrind = shutil.which('valgrind')
    with tempfile.TemporaryDirectory(prefix='iron-view-stub-') as work:
        os.mkdir(os.path.join(work, 'src'))
        with open(os.path.join(work, 'iron.toml'), 'w') as f:
            f.write('[package]\nname = "crates-2"\nversion = "0.1.0"\ntype = "lib"\n')
        with open(os.path.join(work, 'src', 'lib.iron'), 'w') as f:
            f.write(LIB + MANY)
        p = run([os.path.join(build, 'iron'), 'build', '--borrow-check=off'], cwd=work, env=env)
        stub_path = os.path.join(work, 'target', 'crates-2.iron-stub')
        if p.returncode or not os.path.exists(stub_path):
            sys.exit(f'FAIL: the library does not build\n{p.stdout}')
        stub = open(stub_path).read()
        if '//iron:changes all' not in stub:
            sys.exit('FAIL: no function of the library states `//iron:changes all`')

        def one(name):
            text, want = CASES[name]
            packed, whole = (os.path.join(work, f'{name}.{k}.iron') for k in ('packed', 'whole'))
            with open(packed, 'w') as f:
                f.write(f'-- @file: "crates-2.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n'
                        f'{stub}-- @file: "app.iron" @line: 1\n{text}')
            with open(whole, 'w') as f:
                f.write(LIB + MANY + text)
            bad = []
            for flags in (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict']):
                mode = flags[0]
                got = verdict(run([ironc, 'check', *flags, '--packed-source', packed]))
                src = verdict(run([ironc, 'check', *flags, whole]))
                # A value lent to a call that changes it is E0377 with the
                # checker, whatever is read (borrow_operands.c).
                if flags != ['--borrow-check=off'] and name.startswith('l_') and want == ACCEPT:
                    if got != src:
                        bad.append(f'{name} [{mode}]: stub {got}, source {src}')
                    continue
                if src != want:
                    bad.append(f'{name} [{mode}]: source {src}, expected {want}')
                through = REJECT if name in MORE else want
                if got != through:
                    bad.append(f'{name} [{mode}]: stub {got}, expected {through}')
            if want == REJECT and valgrind and name not in NO_READ | NOT_BUILT:
                exe = os.path.join(work, name)
                b = run([ironc, 'build', '--no-borrow-check', '--packed-source', packed,
                         '-L' + os.path.join(work, 'target'), '-lcrates-2', '-o', exe], cwd=work)
                if b.returncode:
                    bad.append(f'{name}: does not build: {b.stdout[-300:]}')
                else:
                    ran = run([valgrind, '-q', '--error-exitcode=99', exe])
                    if name in COPIED:
                        if ran.returncode or 'name number' not in ran.stdout:
                            bad.append(f'{name}: is given a copy, and fails when it runs: {ran.stdout[-300:]}')
                    # (A write into an element a call reads stops, #2876.)
                    elif ran.returncode == 0:
                        bad.append(f'{name}: rejected, and does not fail when it runs')
            return bad

        with ThreadPoolExecutor(jobs) as pool:
            bad = [line for lines in pool.map(one, CASES) for line in lines]
    for line in bad:
        print('FAIL', line)
    print(f'{len(CASES)} programs, {len(bad)} failures' + ('' if valgrind else ' (no valgrind)'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
