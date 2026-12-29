#!/usr/bin/env python3
"""An object declared `nocopy` given where the parameter is the optional of
its type (#3180): `use(g)` for `func use(v: M?)`.

A `nocopy` value is never copied for a by-value parameter: the callee reads
it where the caller keeps it. So `v: M?` given an `M` must do what `v: M`
does, whatever changes the object under another name while the call runs.
Each program is built twice, with the parameter `M?` tested for null and
with the parameter `M`, and both are run under valgrind: the same output,
the same end (the same message where it stops), and no memory error or leak.
A wrapped argument was a copy of the bytes, which read freed memory after
the object was replaced and gave a number as it had been.

  place   where the object lies: a global, a field, an element of a list, of
          a list in columns, of an array of fixed size, of a bounded vector,
          a local that a closure shares, the variable of a loop, the object
          behind a `shared` handle or a `heap` binding, a parameter given on, a
          captured parameter, a narrowed optional, the payload of a match
          arm, an implementor narrowed by `is`, a temporary
  use     what the callee does with it around the change
  change  what happens to the object meanwhile
  way     function, method, `init`, function value, interface

An object of one Bool, whose address may be odd, and a library that is given
the object by a program and gives it to a function of the program, are
written out below.

Usage: plain_in_optional_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--shard K/N] [--flag FLAG] [--keep DIR] [--expect-broken]
--expect-broken: for a compiler without the fix; fails if every program
does what it should.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

KINDS = {
    # what the object owns beside its number
    'owning': ('    var s: String\n    var xs: [Int]\n',
               '        self.s = "name number {k} long enough for the heap"\n        self.xs = [k, k, k]\n',
               '{v.n} {v.s} {v.xs.sum()}'),
    'number': ('', '', '{v.n}'),
    'locked': ('    var c: Mutex[Int]\n', '        self.c = Mutex(k)\n', '{v.n} {held(v.c)}'),
    'nested': ('    var q: Q\n', '        self.q = Q(k)\n', '{v.n} {v.q.s}'),
    'dropping': ('    var s: String\n',
                 '        self.s = "name number {k} long enough for the heap"\n', '{v.n} {v.s}'),
}

# place: (declarations, the changes it can have, statement of main that calls)
PLACES = {
    'global': ('var g: M = M(5)\n', 'g', 'CALL(g)'),
    # (a zero after the object: where an optional has its flag)
    'field': ('object H {\n    var m: M\n    var z: Int\n    init(k: Int) {\n        self.m = M(k)\n        self.z = 0\n    }\n}\nvar h: H = H(5)\n', 'h.m', 'CALL(h.m)'),
    'list': ('var ms: [M] = [M(4), M(5)]\n', 'ms[1]', 'CALL(ms[1])'),
    'columns': ('var ms: [M, layout: soa] = [M(4), M(5)]\n', 'ms[1]', 'CALL(ms[1])'),
    'array': ('var ms: [M; 2] = [M(4), M(5)]\n', 'ms[1]', 'CALL(ms[1])'),
    'bounded': ('var ms: [M; <=3] = [M(4), M(5)]\n', 'ms[1]', 'CALL(ms[1])'),
    'loop': ('var ms: [M] = [M(5)]\n', 'ms[0]', 'for m in ms { CALL(m) }'),
    'shared': ('object H {\n    var m: M\n    init(k: Int) { self.m = M(k) }\n}\n'
               'var h: shared H = shared H(5)\n', 'h.m', 'CALL(h.m)'),
    'heap': ('var g: M = M(4)\n', 'g', 'val b = heap M(5)\n    CALL(b)\n    free b'),
    'parameter': ('var g: M = M(5)\nfunc outer(p: M) { CALL(p) }\n', 'g', 'outer(g)'),
    'variable': ('var g: M = M(5)\nfunc outer(var p: M) { CALL(p) }\n', 'g', 'outer(g)'),
    'receiver': ('var g: M = M(5)\n', 'g', 'g.pass_self()'),
    'pointer': ('var g: M = M(5)\nfunc outer(p: *H) { CALL(p.m) }\nobject H {\n    var m: M\n'
                '    init(k: Int) { self.m = M(k) }\n}\nvar h: H = H(5)\n', 'h.m', 'outer(h)'),
    'map': ('func filled() -> Map[Int, M] {\n    var r: Map[Int, M] = Map()\n    r.put(1, M(5))\n    return r\n}\n'
            'var ms: Map[Int, M] = filled()\n', 'ms', 'CALL(ms.get(1))'),
    'given_on': ('var g: M = M(5)\nfunc outer(p: P) {\n    WHEN(p) {\n    CALL(p)\n    }\n}\n', 'g', 'outer(g)'),
    'untested': ('var g: M = M(5)\nfunc outer(p: P) { CALL(p) }\n', 'g', 'outer(g)'),
    'captured': ('var g: M = M(5)\nfunc run(f: func() -> Void) { f() }\n'
                 'func outer(p: P) { run(func() { CALL(p) }) }\n', 'g', 'outer(g)'),
    'narrowed': ('var g: M? = M(5)\n', 'g', 'val t = 1\n    CALLNARROW'),
    'payload': ('enum E {\n    A(M),\n    B\n}\nvar g: E = E.A(M(5))\n', None,
                'match g {\n        E.A(m) -> { CALL(m) }\n        E.B -> {}\n    }'),
    'implementor': (None, None, 'outer(w)'),
    'temporary': ('var g: M = M(4)\n', 'g', 'CALL(M(5))'),
    'made': ('var g: M = M(4)\nfunc make() -> M { return M(5) }\n', 'g', 'CALL(make())'),
    'local': ('', 'l', 'var l: M = M(5)\n    CALLWITH(l)'),
}
USES = {
    'read': 'show(v)',
    'before': 'show(v)\n        CHANGE',
    'after': 'CHANGE\n        show(v)',
    'number': 'CHANGE\n        println("{v.n}")',
    'both': 'show(v)\n        CHANGE\n        show(v)',
    'on_plain': 'inner(v)',
    'on_optional': 'inner_optional(v)',
    'beside': 'beside(v, changed())',
    'beside_optional': 'beside_optional(v, changed())',
    'converted': 'converted(v)',
    'converted_lambda': 'run_it(func() { converted(v) })',
    'method': 'CHANGE\n        println("{v.look()}")',
    'lambda': 'run_it(func() {\n            CHANGE\n            show(v)\n        })',
    'task': 'CHANGE\n        val t = spawn("t") { return v.n }\n        val n = await t\n        println("{n}")',
    'pointer': 'val p: *M = v\n        CHANGE\n        println("{p.n}")',
    'loop': 'for i in range(2) {\n            println("{v.n}")\n            CHANGE\n        }',
}
CHANGES = {
    'none': 'other += 1',
    'replace': 'PLACE = M(9)',
    'number': 'PLACE.n = 9',
    'method': 'PLACE.set(9)',
}
WAYS = ('function', 'method', 'init', 'value', 'interface')


def program(place, use, change, kind, way, optional):
    """The source, or None for a combination that is not written."""
    decl, target, call = PLACES[place]
    fields, init, shown = KINDS[kind]
    # What holds the object is assigned as a whole; an optional is not
    # narrowed by a test where a global names it.
    if place in ('payload', 'implementor', 'narrowed') and change in ('number', 'method'):
        return None
    if place == 'map' and change in ('number', 'method'):
        return None
    # The lambda beside the local that it assigns is lent, not kept.
    if place == 'local' and way == 'value':
        return None
    # A task in an `init` is not awaited there.
    if use == 'task' and way == 'init':
        return None
    write = CHANGES[change]
    if place == 'payload' and change == 'replace':
        write = 'g = E.A(M(9))'
    elif place == 'map' and change == 'replace':
        write = 'ms.put(1, M(9))'
    elif place == 'implementor' and change == 'replace':
        write = 'w = M(9)'
    elif target:
        write = write.replace('PLACE', target)
    local = place == 'local'
    par = 'M?' if optional else 'M'
    when = (lambda n: f'if {n} != null') if optional else (lambda n: f'if {n}.n > 0')
    faced = place == 'implementor' or use.startswith('converted')
    impl = ' impl W' if faced else ''
    src = ''
    if kind == 'nested':
        src += ('nocopy object Q {\n    var s: String\n'
                '    init(k: Int) { self.s = "name number {k} long enough for the heap" }\n}\n')
    if kind == 'locked':
        src += 'func held(c: Mutex[Int]) -> Int {\n    val g = c.lock()\n    return g.get()\n}\n'
    if faced:
        src += 'interface W {\n    readonly func look() -> Int\n}\n'
    drop = '    drop { ended += 1 }\n' if kind == 'dropping' else ''
    giver = '    func pass_self() { CALL(self) }\n' if place == 'receiver' else ''
    src += (f'var other: Int = 0\nvar ended: Int = 0\nnocopy object M{impl} {{\n    var n: Int\n{fields}'
            f'    init(k: Int) {{\n        self.n = k\n{init}    }}\n'
            f'    readonly func look() -> Int {{ return self.n }}\n'
            f'    func set(k: Int) {{ self.n = k }}\n{giver}{drop}}}\n')
    if faced:
        src += ('object Z impl W {\n    var q: Int\n    init() { self.q = 0 }\n'
                '    readonly func look() -> Int { return 0 }\n}\nvar spare_w: W = Z()\n')
    if place == 'implementor':
        src += 'var w: W = M(5)\n'
        decl = 'func outer(p: W) {\n    if p is M { CALL(p) }\n}\n'
    fpar = ', f: func() -> Void' if local else ''
    farg = ', f' if local else ''
    marg = f', func() {{ {write} }}' if local else ''
    change_call = 'f()' if local else 'change()'

    def calls(text, farg=farg):
        def one(m):
            a = m.group(1)
            return {'function': f'read({a}{farg})', 'value': f'through(read, {a}{farg})',
                    'method': f'R().read({a}{farg})', 'init': f'val made = R2({a}{farg})',
                    'interface': f'over(R(), {a}{farg})'}[way]
        return re.sub(r'CALL(?:WITH)?\((M\(5\)|make\(\)|ms\.get\(1\)|[\w.\[\]]+)\)', one, text)

    decl = decl.replace('P)', par + ')') if 'P)' in decl else decl
    decl = re.sub(r'WHEN\((\w+)\)', lambda m: when(m.group(1)), decl)
    if place == 'narrowed':
        # (a global is not narrowed by a test: a parameter is)
        call = 'outer(g)'
        decl += 'func outer(p: M?) {\n    if p != null { CALL(p) }\n}\n'
    src += decl.split('func ')[0] if 'func ' in decl else decl
    rest = decl[len(decl.split('func ')[0]):] if 'func ' in decl else ''
    if not local:
        src += f'func change() {{ {write} }}\n'
        src += 'func changed() -> Int {\n    change()\n    return 1\n}\n'
    else:
        src += 'func changed(f: func() -> Void) -> Int {\n    f()\n    return 1\n}\n'
    src += f'func show(v: M) {{ println("{shown}") }}\n'
    src += f'func inner(v: M{fpar}) {{\n    {change_call}\n    show(v)\n}}\n'
    src += f'func inner_optional(v: {par}{fpar}) {{\n    {when("v")} {{\n        {change_call}\n        show(v)\n    }}\n}}\n'
    if faced:
        src += f'func converted(w: W{fpar}) {{\n    {change_call}\n    println("{{w.look()}}")\n}}\n'
    src += 'func beside(v: M, k: Int) { show(v) }\nfunc run_it(f: func() -> Void) { f() }\n'
    src += f'func beside_optional(v: {par}, k: Int) {{\n    {when("v")} {{ show(v) }}\n}}\n'
    text = USES[use].replace('CHANGE', change_call)
    if local:
        text = re.sub(r'\b(inner|inner_optional|converted)\(v\)', r'\1(v, f)', text).replace('changed()', 'changed(f)')
    body = f'{when("v")} {{\n        {text}\n    }}'
    if way in ('function', 'value'):
        src += f'func read(v: {par}{fpar}) {{\n    {body}\n}}\n'
    if way == 'value':
        ft = f'func({par}{", func() -> Void" if local else ""}) -> Void'
        src += f'func through(r: {ft}, v: {par}{fpar}) {{ r(v{farg}) }}\n'
    if way in ('method', 'interface'):
        im = ' impl Reader' if way == 'interface' else ''
        if im:
            src += (f'interface Reader {{\n    func read(v: {par}{fpar})\n}}\n'
                    f'object R3 impl Reader {{\n    var q: Int\n    init() {{ self.q = 0 }}\n'
                    f'    func read(v: {par}{fpar}) {{ println("other") }}\n}}\nvar spare: Reader = R3()\n'
                    f'func over(var r: Reader, v: {par}{fpar}) {{ r.read(v{farg}) }}\n')
        src += (f'object R{im} {{\n    var q: Int\n    init() {{ self.q = 0 }}\n'
                f'    func read(v: {par}{fpar}) {{\n    {body}\n    }}\n}}\n')
    if way == 'init':
        src += f'object R2 {{\n    var q: Int\n    init(v: {par}{fpar}) {{\n        self.q = 0\n    {body}\n    }}\n}}\n'
    text = calls(rest) + f'func main() {{\n    {calls(call, marg)}\n    println("end {{ended}}")\n}}\n'
    text = text.replace('R().read(', 'var r = R()\n    r.read(').replace('over(R(), ', 'var r: Reader = R()\n    over(r, ')
    return (calls(src) if place == 'receiver' else src) + text


def cells():
    seen = set()

    def add(*c):
        if c not in seen:
            seen.add(c)
            return [c]
        return []
    for place in PLACES:
        for change in CHANGES:
            yield from add(place, 'both', change, 'owning', 'function')
        for use in ('on_optional', 'on_plain', 'after'):
            yield from add(place, use, 'replace', 'owning', 'function')
        for way in ('value', 'method'):
            yield from add(place, 'after', 'replace', 'owning', way)
    for place in ('list', 'columns', 'field', 'captured'):
        for use in ('converted', 'converted_lambda', 'lambda'):
            for change in CHANGES:
                yield from add(place, use, change, 'owning', 'function')
    for use in USES:
        for change in CHANGES:
            yield from add('global', use, change, 'owning', 'function')
        for way in WAYS:
            yield from add('field', use, 'replace', 'owning', way)
        yield from add('local', use, 'replace', 'owning', 'function')
    for kind in KINDS:
        for place in ('global', 'list', 'columns', 'captured'):
            for change in ('replace', 'number', 'none'):
                yield from add(place, 'both', change, kind, 'function')


BYTE = '''nocopy object B {
    var on: Bool
    init(k: Bool) { self.on = k }
}
object H {
    var a: B
    var b: B
    var c: B
    init() {
        self.a = B(true)
        self.b = B(true)
        self.c = B(true)
    }
}
var h: H = H()
func show(v: B) { println("{v.on}") }
func last(v: PAR) {
    WHEN { show(v) }
}
func read(v: PAR) {
    WHEN {
        h.b = B(false)
        show(v)
        last(v)
    }
}
func main() {
    read(h.b)
    last(h.a)
    last(h.c)
}
'''


LIBRARY = '''pub nocopy object M {
    pub var n: Int
    pub var s: String
    pub init(k: Int) {
        self.n = k
        self.s = "name number {k} long enough for the heap"
    }
}
pub func show(v: M) { println("{v.n} {v.s}") }
pub func read(v: M?, f: func() -> Void) {
    if v != null {
        f()
        show(v)
    }
}
pub func through(v: M, g: func(M?) -> Void) { g(v) }
'''
USER = '''var g: M = M(5)
func change() { g = M(9) }
func mine(v: M?) {
    if v != null {
        change()
        show(v)
    }
}
func main() {
    read(g, func() { g = M(8) })
    through(g, mine)
    read(null, change)
    read(M(3), change)
}
'''


def library(ironc, work, valgrind):
    """The library and the program are two builds. The problem, or None."""
    ironc = os.path.abspath(ironc)
    iron = os.path.join(os.path.dirname(ironc), 'iron')
    if not os.path.exists(iron):
        return f'no iron next to {ironc}'
    lib = os.path.join(work, 'library', 'keep')
    os.makedirs(os.path.join(lib, 'src'), exist_ok=True)
    with open(os.path.join(lib, 'iron.toml'), 'w') as f:
        f.write('[package]\nname = "keep"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(lib, 'src', 'lib.iron'), 'w') as f:
        f.write(LIBRARY)
    env = dict(os.environ, IRON_OFFLINE='1', PATH=os.path.dirname(ironc) + os.pathsep + os.environ.get('PATH', ''))
    b = subprocess.run([iron, 'build', '--borrow-check=off'], cwd=lib, env=env, capture_output=True, text=True, timeout=600)
    stub = os.path.join(lib, 'target', 'keep.iron-stub')
    if b.returncode != 0 or not os.path.exists(stub):
        return f'the library does not build: {(b.stdout + b.stderr)[:400]}'
    top = os.path.dirname(lib)
    text = open(stub).read()
    with open(os.path.join(top, 'p.iron'), 'w') as f:
        f.write(f'-- @file: "keep.iron-stub" @line: 1 @lines: {len(text.splitlines())}\n{text}'
                f'-- @file: "p.iron" @line: 1\n{USER}')
    b = subprocess.run([ironc, 'build', '--borrow-check=off', '--packed-source', 'p.iron', '-Lkeep/target', '-lkeep', '-o', 'p.bin'],
                       cwd=top, env=env, capture_output=True, text=True, timeout=600)
    if b.returncode != 0:
        return f'the program does not build: {(b.stdout + b.stderr)[:400]}'
    cmd = ['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite,indirect',
           '--error-exitcode=77'] if valgrind else []
    r = subprocess.run(cmd + ['./p.bin'], cwd=top, capture_output=True, text=True, timeout=600)
    want = ''.join(f'{k} name number {k} long enough for the heap\n' for k in (8, 9, 3))
    if r.returncode != 0 or r.stdout != want:
        return f'exit {r.returncode}, printed {r.stdout!r}, {r.stderr[:400]}'
    return None


def outcome(ironc, d, src, flags, valgrind):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'x.iron'), 'w') as f:
        f.write(src)
    b = subprocess.run([ironc, 'build', '--borrow-check=off', 'x.iron', *flags, '-o', 'x.bin'], cwd=d,
                       env=dict(os.environ, IRON_OFFLINE='1'), capture_output=True, text=True, timeout=600)
    if b.returncode != 0:
        return 'refused', ' '.join(sorted(set(re.findall(r'E\d{4}', b.stdout + b.stderr)))) or 'C', \
            (b.stdout + b.stderr)[:600]
    cmd = ['valgrind', '-q', '--leak-check=full', '--show-leak-kinds=definite,indirect',
           '--errors-for-leak-kinds=definite,indirect', '--error-exitcode=77'] if valgrind else []
    r = subprocess.run(cmd + ['./x.bin'], cwd=d, capture_output=True, text=True, timeout=600)
    shutil.rmtree(os.path.join(d, '.iron-build'), ignore_errors=True)
    # (A program that stops leaves what it had.)
    if re.search(r'^==\d+== ' + ('' if r.returncode in (0, 77) else '(?:Invalid|Conditional|Use of)'), r.stderr, re.M):
        return 'memory error', '', r.stderr[:600]
    stop = re.search(r'^iron: .*', r.stderr, re.M)
    return f'exit {r.returncode}', r.stdout + (stop.group(0) if stop else ''), r.stderr[:300]


def run_one(job):
    ironc, work, name, srcs, flags, valgrind = job
    got = [outcome(ironc, os.path.join(work, name, w), s, flags, valgrind) for w, s in zip(('plain', 'optional'), srcs)]
    (ps, pt, pd), (os_, ot, od) = got
    if ps == 'refused' and pt == 'C' or os_ == 'refused' and ot == 'C':
        return name, 'does not build', pd if pt == 'C' and ps == 'refused' else od, ps
    if 'memory error' in (ps, os_):
        return name, 'memory error', f'{ps} / {os_}: {pd if ps == "memory error" else od}', ps
    # A match arm whose subject a call changes is refused (E0377).
    if ps == 'refused' and not name.startswith('payload_'):
        return name, 'refused', pd, ps
    if (ps, pt) != (os_, ot):
        return name, 'differs', f'`M`: {ps} {pt!r}; `M?`: {os_} {ot!r} {od if os_ == "refused" else ""}', ps
    return name, 'ok', '', ps


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--shard', default='1/1', help='K/N: every Nth pair from the Kth')
    ap.add_argument('--flag', action='append', default=[])
    ap.add_argument('--keep')
    ap.add_argument('--expect-broken', action='store_true')
    ap.add_argument('--verbose', action='store_true')
    a = ap.parse_args()
    valgrind = shutil.which('valgrind') is not None
    work = a.keep or tempfile.mkdtemp(prefix='plain_in_optional_')
    jobs = []
    for c in cells():
        srcs = [program(*c, optional) for optional in (False, True)]
        name = '_'.join(c)
        if srcs[0] is not None and a.only in name:
            jobs.append((os.path.abspath(a.ironc), work, name, srcs, a.flag, valgrind))
    if a.only in 'byte':
        jobs.append((os.path.abspath(a.ironc), work, 'byte',
                     [BYTE.replace('PAR', p).replace('WHEN', w) for p, w in (('B', 'if true'), ('B?', 'if v != null'))],
                     a.flag, valgrind))
    k, n = map(int, a.shard.split('/'))
    jobs = jobs[k - 1::n]
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        results = list(pool.map(run_one, jobs))
    if k == 1 and a.only in 'library':
        problem = library(a.ironc, work, valgrind)
        results.append(('library', 'fails' if problem else 'ok', problem or '', 'exit 0'))
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    failed = [r for r in results if r[1] != 'ok']
    if a.verbose:
        for r in results:
            print(f'{r[0]}: {r[1]} ({r[3]})')
    for name, status, detail, _ in failed:
        print(f'FAIL {name}: {status}: {detail}')
    counts = {}
    for r in results:
        counts[r[3]] = counts.get(r[3], 0) + 1
    told = ', '.join(f'{k}: {v}' for k, v in sorted(counts.items()))
    if a.expect_broken:
        print(f'plain_in_optional_matrix: {len(failed)} of {len(results)} pairs are wrong')
        return 0 if failed else 1
    if failed or not results or (not a.only and counts.get('exit 0', 0) < 160 // n):
        print(f'plain_in_optional_matrix FAILED: {len(failed)} of {len(results)} pairs ({told})')
        return 1
    print(f'plain_in_optional_matrix OK ({len(results)} pairs; {told})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
