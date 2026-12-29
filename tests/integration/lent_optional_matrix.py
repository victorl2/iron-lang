#!/usr/bin/env python3
"""A value given by value where the parameter reads it at the caller's place,
and the place, an optional, is left null or given another value (#3068).

A `nocopy` object in an optional is never copied for a by-value parameter:
the parameter is the address of the caller's place. The callee tests it for
null and may then run code that writes the place under another name. A read
of the value after that gives what the place holds now, and stops the
program where it holds none (iron_runtime.h, IRON_LENT_VALUE_CHECK); it
never gives the bytes of no value and never reads freed memory.

  form    optional  `v: M?`, read under `if v != null`
          early     `v: M?`, read after `if v == null { return }`
          whole     `v: N`, the object whose optional field is tested
          plain     an `M` that is no optional, given where the parameter is
                    `M?`; what changes it meanwhile is asked in
                    plain_in_optional_matrix.py (#3180)
  use     read      a field of the value after the change
          part      a part that owns a list and a String
          lend      the value given on by value; the callee makes the change
          beside    the value given on by value beside an argument whose
                    code makes the change
          wrap      the value given on where the parameter is `M?`
          wrapmethod, wrapinit   the same, the parameter of a method, of `init`
          method    a readonly method of the value, which makes the change
          lambda    a lambda that captures the parameter
          after     a lambda whose callee makes the change before it runs it
          task      a task that borrows the parameter, started after the change
          loop      read, change, read again
          last      read before the change and never again
          pointer   a pointer to a part, read after the change
  change  none      another place is written
          null      the place is assigned null
          deep      the same, three calls down
          new       the place is assigned another value
          nullnew   null, then another value
          replaced  the object the place is a field of is replaced by one
                    whose place is null
  kind    plain     the value holds a number
          owning    the value holds a number, a String and a list
  way     function, method, closure (a function value), interface

Each program is built and run under valgrind and must print what this
script computes or stop with the message it names, without a memory error.
The generated C of three of them is read too: a function that leaves no
place null has no check.

A pointer to a part, read after the place was left null, is stale (#2995).

Usage: lent_optional_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--flag FLAG] [--keep DIR] [--expect-broken]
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

READS = 'a value was set to null while a call that reads it is running'
CHANGES_IT = 'a value was set to null while a call that changes it is running'
STALE = 'stale pointer dereference'

FORMS = ('optional', 'early', 'whole', 'plain')
USES = ('read', 'part', 'lend', 'beside', 'wrap', 'wrapmethod', 'wrapinit', 'method', 'lambda',
        'after', 'task', 'loop', 'last', 'pointer')
CHANGES = ('none', 'null', 'deep', 'new', 'nullnew', 'replaced')
KINDS = ('plain', 'owning')
WAYS = ('function', 'method', 'closure', 'interface')

PART = {
    'plain': '''object Part {
    var n: Int
    init(k: Int) { self.n = k }
}
func show(p: Part) { println("{p.n}") }
''',
    'owning': '''object Part {
    var n: Int
    var s: String
    var xs: [Int]
    init(k: Int) {
        self.n = k
        self.s = "name number {k} long enough for the heap"
        self.xs = [k, k, k]
    }
}
func show(p: Part) { println("{p.n} {p.s} {p.xs.sum()}") }
''',
}


def shown(kind, k):
    return f'{k}' if kind == 'plain' else f'{k} name number {k} long enough for the heap {3 * k}'


def program(form, use, change, kind, way):
    """The source and what is accepted: a list of (output, message or None)."""
    if form == 'plain' and (use not in ('wrap', 'wrapmethod', 'wrapinit') or change != 'none'):
        return None
    # A field path is tested again after every call (E0204).
    if form == 'whole' and use in ('beside', 'read', 'part', 'lambda', 'after', 'task', 'loop', 'last'):
        return None
    # The other ways of calling lend the argument alike, and `deep` tells
    # how far the analysis of who leaves a place null sees.
    if way != 'function' and (use not in ('read', 'lend', 'beside', 'wrap') or kind == 'owning' or change == 'deep'):
        return None
    if change == 'deep' and use not in ('read', 'lend', 'wrap', 'method'):
        return None
    place = 'g.m' if form == 'plain' else 'g.o'
    write = {
        'none': 'other += 1',
        'null': f'{place} = null',
        'deep': 'wipe(3)',
        'new': f'{place} = M(9)',
        'nullnew': f'{place} = null\n    {place} = M(9)',
        'replaced': 'g = N(0)',
    }[change]
    v = 'v.o' if form == 'whole' else 'v'
    body = {
        'read': 'change()\n    println("{V.p.n}")',
        'part': 'change()\n    show(V.p)',
        'lend': 'inner(V)',
        'beside': 'both(V, changed())',
        'wrap': 'inner_optional(V)',
        'method': 'V.look()',
        'wrapmethod': 'var i = Inner()\n    i.take(V)',
        'wrapinit': 'val i = Made(V)',
        'after': 'run_after(func() { show(V.p) })',
        'task': 'change()\n    val t = spawn("t") { return V.p.n }\n    val n = await t\n    println("{n}")',
        'lambda': 'run(func() {\n        change()\n        show(V.p)\n    })',
        'loop': 'for i in range(2) {\n        println("{V.p.n}")\n        change()\n    }',
        'last': 'show(V.p)\n    change()',
        'pointer': 'val p: *Part = V.p\n    change()\n    println("{p.n}")',
    }[use].replace('V', v)
    if form == 'optional':
        body = 'if v != null {\n    ' + body + '\n    }'
    elif form == 'early':
        body = 'if v == null { return }\n    ' + body
    elif form == 'whole':
        body = 'if v.o != null {\n    ' + body + '\n    }'
    param = {'whole': 'N', 'plain': 'M'}.get(form, 'M?')
    arg = {'whole': 'g', 'plain': 'g.m'}.get(form, 'g.o')

    src = PART[kind] + f'''var other: Int = 0
nocopy object M {{
    var p: Part
    init(k: Int) {{ self.p = Part(k) }}
    func look() {{
        change()
        show(self.p)
    }}
}}
nocopy object N {{
    var o: M?
    var m: M
    init(k: Int) {{
        if k > 0 {{ self.o = M(k) }} else {{ self.o = null }}
        self.m = M(k + 7)
    }}
}}
var g: N = N(5)
func wipe(d: Int) {{
    if d > 0 {{ wipe(d - 1) }} else {{ g.o = null }}
}}
func change() {{
    {write}
}}
func inner(v: M) {{
    change()
    show(v.p)
}}
func changed() -> Int {{
    change()
    return 1
}}
func both(v: M, k: Int) {{ show(v.p) }}
func inner_optional(v: M?) {{
    if v != null {{
        change()
        show(v.p)
    }}
}}
func run(f: func() -> Void) {{ f() }}
func run_after(f: func() -> Void) {{
    change()
    f()
}}
object Inner {{
    var q: Int
    init() {{ self.q = 0 }}
    func take(v: M?) {{
        if v != null {{
            change()
            show(v.p)
        }}
    }}
}}
object Made {{
    var q: Int
    init(v: M?) {{
        self.q = 0
        if v != null {{
            change()
            show(v.p)
        }}
    }}
}}
'''
    if use == 'method':
        # `look` changes nothing of its receiver, and prints and writes a
        # global, which a readonly method may not: the receiver is a `var`.
        return None if form != 'optional' else method_program(src, change, kind)
    if way == 'function':
        src += f'func read(v: {param}) {{\n    {body}\n}}\nfunc main() {{\n    read({arg})\n'
    elif way == 'closure':
        src += (f'func read(v: {param}) {{\n    {body}\n}}\n'
                f'func call(f: func({param}) -> Void) {{ f({arg}) }}\nfunc main() {{\n    call(read)\n')
    else:
        impl = ' impl Reader' if way == 'interface' else ''
        if way == 'interface':
            src += f'interface Reader {{ func read(v: {param}) }}\n'
            src += (f'object Other impl Reader {{\n    var q: Int\n    init() {{ self.q = 0 }}\n'
                    f'    func read(v: {param}) {{ println("other") }}\n}}\n')
        src += (f'object Real{impl} {{\n    var q: Int\n    init() {{ self.q = 0 }}\n'
                f'    func read(v: {param}) {{\n    {body}\n    }}\n}}\n')
        if way == 'interface':
            src += (f'func call(var r: Reader) {{ r.read({arg}) }}\nfunc main() {{\n'
                    f'    if other > 0 {{\n        var o = Other()\n        call(o)\n    }}\n'
                    f'    var r = Real()\n    call(r)\n')
        else:
            src += f'func main() {{\n    var r = Real()\n    r.read({arg})\n'
    src += '    println("end")\n}\n'
    return src, expected(form, use, change, kind)


def method_program(src, change, kind):
    """The receiver of a readonly method, whose change is made by an
    argument's function: a readonly method may not print."""
    src = re.sub(r'    func look\(\) \{\n.*?\n    \}\n',
                 '    readonly func look(f: func() -> Int) -> Int { return f() * 0 + self.p.n }\n', src, flags=re.S)
    src += ('func read(v: M?) {\n    if v != null { println("{v.look(changed)}") }\n}\n'
            'func main() {\n    read(g.o)\n    println("end")\n}\n')
    return src, expected('optional', 'method', change, 'plain')


def expected(form, use, change, kind):
    old = 12 if form == 'plain' else 5
    text = (lambda k: f'{k}') if use in ('read', 'task', 'loop', 'pointer') else (lambda k: shown(kind, k))
    if change == 'none':
        return [((f'{old}\n{old}\nend' if use == 'loop' else f'{text(old)}\nend'), None)]
    if use == 'last':
        return [(f'{text(old)}\nend', None)]
    before = f'{old}\n' if use == 'loop' else ''
    if change == 'new':
        return [(f'{before}{text(9)}\nend', None)]
    if use in ('lend', 'method'):
        # The value is given on by the address of the bytes in the
        # optional, which is pinned (#2336).
        return [('', CHANGES_IT)]
    if use == 'pointer':
        return [('', STALE)]
    if change == 'nullnew':
        return [(f'{before}{text(9)}\nend', None)]
    return [(before.strip(), READS)]


def run_one(job):
    ironc, d, name, src, want, valgrind, flags = job
    with open(os.path.join(d, 'x.iron'), 'w') as f:
        f.write(src)
    env = dict(os.environ, IRON_OFFLINE='1')
    b = subprocess.run([ironc, 'build', '--borrow-check=off', 'x.iron', *flags, '-o', 'x.bin'], cwd=d, env=env,
                       capture_output=True, text=True, timeout=300)
    if b.returncode != 0:
        return name, 'does not build', (b.stdout + b.stderr)[:400]
    cmd = ['valgrind', '-q', '--error-exitcode=77'] if valgrind else []
    if valgrind and all(m is None for _, m in want):
        cmd += ['--leak-check=full', '--errors-for-leak-kinds=definite,indirect']
    r = subprocess.run(cmd + ['./x.bin'], cwd=d, capture_output=True, text=True, timeout=300)
    shutil.rmtree(os.path.join(d, '.iron-build'), ignore_errors=True)
    if re.search(r'^==\d+== ', r.stderr, re.M):
        return name, 'memory error', r.stderr[:400]
    out = r.stdout.strip()
    for text, message in want:
        if message is None and r.returncode == 0 and out == text:
            return name, 'ok', ''
        if message is not None and r.returncode == -6 and message in r.stderr and out == text:
            return name, 'ok', ''
    return name, 'wrong', f'exit {r.returncode}, printed {out!r}, {r.stderr.strip()[:120]!r}, wanted {want}'


def check_is_quiet(ironc, work):
    """The check is written where the function may leave a place null, and
    nowhere else. The problem found, or None."""
    for change, wanted in (('null', True), ('deep', True), ('none', False)):
        d = os.path.join(work, f'emit_{change}')
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, 'x.iron'), 'w') as f:
            f.write(program('optional', 'read', change, 'plain', 'function')[0])
        b = subprocess.run([ironc, 'build', '--borrow-check=off', 'x.iron', '--emit-c'], cwd=d, env=dict(os.environ, IRON_OFFLINE='1'),
                           capture_output=True, text=True, timeout=300)
        path = os.path.join(d, '.iron-build', 'x.c')
        if b.returncode != 0 or not os.path.exists(path):
            return f'{change}: no C: {(b.stdout + b.stderr)[:300]}'
        body = re.search(r'^void Iron_read\([^\n]*\) \{\n(?:(?!\}).*\n)*\}', open(path).read(), re.M)
        if not body:
            return f'{change}: no C function for read'
        if ('IRON_LENT_VALUE_CHECK(' in body.group(0)) != wanted:
            return f'{change}: the check is {"missing" if wanted else "written"}: {body.group(0)[:600]}'
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--flag', action='append', default=[])
    ap.add_argument('--keep')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    valgrind = shutil.which('valgrind') is not None
    work = a.keep or tempfile.mkdtemp(prefix='lent_optional_')
    jobs = []
    for form in FORMS:
        for use in USES:
            for change in CHANGES:
                for kind in KINDS:
                    for way in WAYS:
                        name = f'{form}_{use}_{change}_{kind}_{way}'
                        made = program(form, use, change, kind, way) if a.only in name else None
                        if made is None:
                            continue
                        d = os.path.join(work, name)
                        os.makedirs(d, exist_ok=True)
                        jobs.append((os.path.abspath(a.ironc), d, name, made[0], made[1], valgrind, a.flag))
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        failed = [r for r in pool.map(run_one, jobs) if r[1] != 'ok']
    if not a.only and not a.expect_broken:
        problem = check_is_quiet(os.path.abspath(a.ironc), work)
        if problem:
            failed.append(('cost', 'generated C', problem))
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for name, status, detail in failed:
        print(f'FAIL {name}: {status}: {detail}')
    if a.expect_broken:
        print(f'lent_optional_matrix: {len(failed)} of {len(jobs)} programs are wrong')
        return 0 if failed else 1
    if failed or not jobs or (not a.only and len(jobs) < 200):
        print(f'lent_optional_matrix FAILED: {len(failed)} of {len(jobs)} programs')
        return 1
    print(f'lent_optional_matrix OK ({len(jobs)} programs)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
