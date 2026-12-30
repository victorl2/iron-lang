#!/usr/bin/env python3
"""An object declared `nocopy` behind two interface values stops the same way in every layout (#2972).

A `Frame` holds a `Shape`, whose implementor holds a `nocopy` object with a
`drop` block. Each of the two lies in the bytes of its interface value or in
a cell of its own. The hold of a value that is lent recorded and guarded the
cell of the outer one only: what lay in a cell inside it was released, and
its `drop` block ran, while an arm or a callee read it.

One program for every combination of

  reader  a callee lent an object that holds the frame, or the frame; an arm
          of a type match on the frame; a callee the binding is lent on to
  change  the list cleared, the token replaced where it lies, the frame
          assigned
  where   `both`: outer and inner are large; `inner`: the outer is small,
          the inner large
  layout  `only`: no other implementor is constructed, both lie in the
          bytes; `spare`: others are, and a large one lies in a cell

The two layouts print the same and end the same way, and where the program
stops for the release of the token no `drop` block of it has run.

An arm that reads its binding after the token was replaced where it lies is
refused in every build (E0377, #2584): those programs must be refused, and
are then built with `--no-borrow-check` and held to the same.

  nested_matrix.py IRONC WORK [-j N] [--flags F] [--no-vg]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PAD = 'abcdefghijklmn'
READERS = {
    'object': 'println("{peek(xs[0])}")',
    'frame': 'println("{peekf(xs[0].f)}")',
    'arm': 'match xs[0].f {\n        Big(b) -> {\n            change()\n            println("{b.area()}")\n        }\n'
           '        else -> println("other")\n    }',
    'armlent': 'match xs[0].f {\n        Big(b) -> println("{peekf(b)}")\n        else -> println("other")\n    }',
}
CHANGES = {'clear': 'xs = []', 'inner': 'xs[0].f.inner(99)', 'assign': 'xs[0].f = Big(5)'}


def program(reader, change, where, layout):
    pad = ''.join(f'    var {c}: Int\n' for c in PAD)
    ini = ''.join(f'        self.{c} = 0\n' for c in PAD)
    opad, oini = ('', '') if where == 'inner' else (pad, ini)
    spare = 'var spare: Shape = Dot(2)\nvar thin: Frame = Thin(3)\n' if layout == 'spare' else ''
    return f'''nocopy object Token {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    readonly func read() -> Int {{ return self.n }}
    drop {{ println("drop token {{self.n}}") }}
}}
interface Shape {{
    readonly func size() -> Int
    func swap(i: Int)
}}
object Dot impl Shape {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    readonly func size() -> Int {{ return self.n }}
    func swap(i: Int) {{ self.n = i }}
}}
object Wide impl Shape {{
    var tok: Token
{pad}    init(n: Int) {{
        self.tok = Token(n)
{ini}    }}
    readonly func size() -> Int {{ return self.tok.read() }}
    func swap(i: Int) {{ self.tok = Token(i) }}
}}
interface Frame {{
    readonly func area() -> Int
    func inner(i: Int)
}}
object Thin impl Frame {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    readonly func area() -> Int {{ return self.n }}
    func inner(i: Int) {{ self.n = i }}
}}
object Big impl Frame {{
    var s: Shape
{opad}    init(n: Int) {{
        self.s = Wide(n)
{oini}    }}
    readonly func area() -> Int {{ return self.s.size() }}
    func inner(i: Int) {{ self.s.swap(i) }}
}}
object Holder {{
    var f: Frame
    init(n: Int) {{ self.f = Big(n) }}
}}
var xs: [Holder] = [Holder(7), Holder(8)]
{spare}func change() {{ {CHANGES[change]} }}
func peek(h: Holder) -> Int {{
    change()
    return h.f.area()
}}
func peekf(f: Frame) -> Int {{
    change()
    return f.area()
}}
func main() {{
    {READERS[reader]}
    println("end")
}}
'''


def refused(case):
    """The arm reads its binding after its value was changed inside (#2584)."""
    return case[0] in ('arm', 'armlent') and case[1] == 'inner'


def run_one(ironc, work, case, flags, vg):
    tag = '_'.join(case)
    src, exe = os.path.join(work, tag + '.iron'), os.path.join(work, tag + '.bin')
    with open(src, 'w') as f:
        f.write(program(*case))
    mode = '--borrow-check=off'
    if refused(case):
        p = subprocess.run([ironc, 'check', mode, src], capture_output=True, text=True, timeout=900, cwd=work)
        if p.returncode == 0 or 'E0377' not in p.stderr + p.stdout or 'as it was matched' not in p.stderr + p.stdout:
            return case, 'does not build: is not refused with E0377'
        mode = '--no-borrow-check'
    p = subprocess.run([ironc, 'build', mode, src, '-o', exe] + flags, capture_output=True, text=True, timeout=900, cwd=work)
    if p.returncode != 0:
        return case, 'does not build: ' + (p.stdout + p.stderr)[-300:]
    p = subprocess.run((['valgrind', '-q', '--error-exitcode=77'] if vg else []) + [exe], capture_output=True,
                       text=True, timeout=900, cwd=work)
    os.remove(exe)
    panic = next((l for l in p.stderr.splitlines() if l.startswith('iron:')), '')
    bad = 'MEMERR ' if 'Invalid' in p.stderr or 'ninitialised' in p.stderr else ''
    return case, f'{bad}rc={p.returncode} [{" | ".join(p.stdout.split(chr(10)))}] {panic}'


def main():
    a = sys.argv[1:]
    ironc, work = os.path.abspath(a[0]), os.path.abspath(a[1])
    flags, jobs, vg = [], 4, True
    i = 2
    while i < len(a):
        if a[i] == '--flags': flags = a[i + 1].split(); i += 2
        elif a[i] == '-j': jobs = int(a[i + 1]); i += 2
        elif a[i] == '--no-vg': vg = False; i += 1
        else: raise SystemExit('bad argument ' + a[i])
    os.makedirs(work, exist_ok=True)
    bases = [(r, c, w) for r in READERS for c in CHANGES for w in ('both', 'inner')]
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        res = dict(ex.map(lambda c: run_one(ironc, work, c, flags, vg),
                          [b + (l,) for b in bases for l in ('only', 'spare')]))
    bad = stops = 0
    for b in bases:
        o, s = res[b + ('only',)], res[b + ('spare',)]
        why = ('does not build, or a memory error' if 'does not build' in o + s or 'MEMERR' in o + s else
               'the layouts differ' if o != s else None)
        if 'a part of a value that is in use was released' in o:
            stops += 1
            if 'drop token 7' in o:
                why = why or 'the drop block ran before the stop'
        if why:
            bad += 1
            print(f'{"_".join(b)}: {why}\n   only : {o}\n   spare: {s}')
    if bad or not stops:
        print(f'iface_layout_nested_matrix FAILED ({bad} of {len(bases)})')
        return 1
    print(f'iface_layout_nested_matrix OK ({len(bases)} combinations in two layouts, {stops} stop at a release)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
