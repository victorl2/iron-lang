#!/usr/bin/env python3
"""What an arm of a type match reads, and whether a change under it stops, does not depend on how the implementor is stored (#2972).

An implementor lies in the interface value when it is small or the only
one the program constructs, and behind a pointer when it is large and
another one is constructed. A binding whose implementor holds an object
declared `nocopy` read the bytes in the first layout and the value where it
is kept in the second: it showed a change or not by the layout (#2971). Releasing a part of it with a `drop` block under the arm, or under a
call the binding is lent on to, stopped the program in the first layout and
ran the block under the reader in the second.

One program, in both layouts, for every combination of

  subject  where the value is kept: a field of an element, an element of a
           `[Shape]`, an optional field, a field of a global, an element of
           an array in a field
  reader   the arm reads the binding (a method, its fields) after the change
           or before it, or lends it on: to a parameter of the interface, of
           its own type, of the optional interface; to a call and reads it
           after the call
  kind     what the implementor holds: nothing more, a `drop` block, a part
           with one, a lock, a list, a `nocopy` object with and without a
           `drop` block
  change   nothing, a String or a number of it, its part, the whole value

The two layouts print the same and end the same way. A part with a `drop`
block of a `nocopy` object that is released under the reader stops the
program before the block runs.

An arm that reads its binding after a method changed a value that cannot be
copied where it lies is refused in every build (E0377, #2584). Those
programs must be refused, and are then built with `--no-borrow-check` and
held to the same: what the run time does for them must not depend on the
layout either, because the checker does not follow every change (#3844).

  match_matrix.py IRONC WORK [--only A,B] [--flags F] [-j N] [--vg]
                  [--kinds A,B] [--all]
"""
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

PAD = 'abcdefghijkl'
PART = '''object Part {
    var n: Int
    var s: String
    init(n: Int) {
        self.n = n
        self.s = name(n)
    }
    readonly func read() -> Int { return self.n }
    drop { println("drop part {self.n} {self.s.len()}") }
}
'''
# kind: (declarations, field, init, what `size` adds, body of `swap`)
KINDS = {
    'plain': ('', '', '', '0', '        self.tag = name(i)\n'),
    'drop': ('', '', '', '0', '        self.tag = name(i)\n'),
    'droppart': (PART, '    var p: Part\n', '        self.p = Part(7)\n', 'self.p.read()',
                 '        self.p = Part(i)\n'),
    'lock': ('', '    var p: Mutex[Int]\n', '        self.p = Mutex(7)\n', '0', '        self.p = Mutex(i)\n'),
    'list': ('', '    var p: [Int]\n', '        self.p = [7]\n', 'self.p[0]', '        self.p = [i]\n'),
    'nocopy': ('nocopy ' + PART, '    var p: Part\n', '        self.p = Part(7)\n', 'self.p.read()',
               '        self.p = Part(i)\n'),
    'nocopyplain': ('''nocopy object Part {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func read() -> Int { return self.n }
}
''', '    var p: Part\n', '        self.p = Part(7)\n', 'self.p.read()', '        self.p = Part(i)\n'),
}

# subject: (declarations after the shapes, the place)
SUBJECTS = {
    'field': ('object Holder {\n    var shape: Shape\n    init(i: Int) { self.shape = Wide(name(i)) }\n}\n'
              'var xs: [Holder] = [Holder(1), Holder(2)]\n', 'xs[i].shape'),
    'elem': ('var xs: [Shape] = [Wide(name(1)), Wide(name(2))]\n', 'xs[i]'),
    'opt': ('object Holder {\n    var shape: Shape?\n    init(i: Int) { self.shape = Wide(name(i)) }\n}\n'
            'var xs: [Holder] = [Holder(1), Holder(2)]\n', 'xs[i].shape'),
    'global': ('object Holder {\n    var shape: Shape\n    init(i: Int) { self.shape = Wide(name(i)) }\n}\n'
               'var g: Holder = Holder(1)\n', 'g.shape'),
    'array': ('object Holder {\n    var shape: [Shape; 2]\n    init(i: Int) { self.shape = [Wide(name(i)), Wide(name(i))] }\n}\n'
              'var xs: [Holder] = [Holder(1), Holder(2)]\n', 'xs[i].shape[1]'),
}
CHANGES = {
    'none': 'println("quiet")',
    'rename': '@.rename(name(10 + i))',
    'bump': '@.bump()',
    'swap': '@.swap(1000 + i)',
    'replace': '@ = Wide(name(30 + i))',
}
READERS = {
    'arm': 'Wide(w) -> {\n                change(i)\n                println("{w.size()}")\n            }',
    'armfield': 'Wide(w) -> {\n                change(i)\n                println("{w.tag.len()} {w.a}")\n            }',
    'armquiet': 'Wide(w) -> {\n                println("{w.size()}")\n                change(i)\n            }',
    'iface': 'Wide(w) -> println("{peek(w, i)}")',
    'object': 'Wide(w) -> println("{peekw(w, i)}")',
    'opt': 'Wide(w) -> println("{peekt(w, i)}")',
    'ifacearm': 'Wide(w) -> {\n                println("{peek(w, i)}")\n                println("{w.size()}")\n            }',
}


def program(subject, reader, kind, change, layout):
    decls, fld, ini, rd, sw = KINDS[kind]
    sdecl, place = SUBJECTS[subject]
    dropblk = '    drop { println("drop wide {self.tag.len()}") }\n' if kind == 'drop' else ''
    act = CHANGES[change]
    act = act.replace('@', place)
    optdecl = ''
    if subject == 'opt' and change in ('rename', 'bump', 'swap'):
        # A method of an optional is called through a narrowing, which an
        # element does not have (E0204): the function it is lent to has one.
        # (The name is made before the test: an operand of the call may not
        # change what the test found, E0377.)
        call = CHANGES[change].replace('@', 's').replace('name(10 + i)', 'to')
        optdecl = (f'func put(var s: Shape?, i: Int) {{\n    val to = name(10 + i)\n    if s != null {{ {call} }}\n'
                   '    if to.len() == 0 { println("no name") }\n}\n')
        act = f'put({place}, i)'
    spare = 'var spare: Shape = Circle(name(0))\n' if layout == 'spare' else ''
    peekt = ('func peekt(s: Shape?, i: Int) -> Int {\n    change(i)\n    if s == null { return 0 }\n    return s.size()\n}\n'
             if reader == 'opt' else '')
    pad = lambda f: ''.join(f.format(c) for c in PAD)
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
{decls}interface Shape {{
    readonly func size() -> Int
    func rename(s: String)
    func bump()
    func swap(i: Int)
}}
object Circle impl Shape {{
    var tag: String
    init(s: String) {{ self.tag = s }}
    readonly func size() -> Int {{ return self.tag.len() }}
    func rename(s: String) {{ self.tag = s }}
    func bump() {{}}
    func swap(i: Int) {{ self.tag = name(i) }}
}}
object Wide impl Shape {{
    var tag: String
{fld}{pad("    var {0}: Int" + chr(10))}    init(s: String) {{
        self.tag = s
{ini}{pad("        self.{0} = 0" + chr(10))}    }}
    readonly func size() -> Int {{ return self.tag.len() * 100000 + self.a * 10000 + {rd} }}
    func rename(s: String) {{ self.tag = s }}
    func bump() {{ self.a = self.a + 1 }}
    func swap(i: Int) {{
{sw}    }}
{dropblk}}}
{spare}{sdecl}{optdecl}func change(i: Int) {{ {act} }}
func peek(s: Shape, i: Int) -> Int {{
    change(i)
    return s.size()
}}
func peekw(s: Wide, i: Int) -> Int {{
    change(i)
    return s.size()
}}
{peekt}func main() {{
    var i = 0
    while i < 2 {{
        match {place} {{
            {READERS[reader]}
            else -> println("other")
        }}
        i = i + 1
    }}
    println("end")
}}
'''


def refused(case):
    """The arm reads its binding after its value was changed inside (#2584)."""
    return (case[1] != 'armquiet' and case[2] in ('lock', 'nocopy', 'nocopyplain') and
            case[3] in ('rename', 'bump', 'swap'))


def run_one(ironc, work, case, flags, vg):
    tag = '_'.join(case)
    src = os.path.join(work, tag + '.iron')
    with open(src, 'w') as f:
        f.write(program(*case))
    exe = os.path.join(work, tag + '.bin')
    mode = '--borrow-check=off'
    if refused(case):
        p = subprocess.run([ironc, 'check', mode, src], capture_output=True, text=True, timeout=900, cwd=work)
        if p.returncode == 0 or 'E0377' not in p.stderr + p.stdout or 'as it was matched' not in p.stderr + p.stdout:
            return tag, 'is not refused with E0377'
        mode = '--no-borrow-check'
    p = subprocess.run([ironc, 'build', mode, src, '-o', exe] + flags, capture_output=True, text=True, timeout=900, cwd=work)
    if p.returncode != 0:
        msg = (p.stdout + p.stderr).strip().splitlines()
        return tag, 'does not build: ' + (next((l for l in msg if 'error' in l), msg[-1] if msg else '?'))[:140]
    p = subprocess.run((['valgrind', '-q', '--error-exitcode=77'] if vg else []) + [exe], capture_output=True, text=True, timeout=900, cwd=work)
    os.remove(exe)
    panic = next((l for l in p.stderr.splitlines() if l.startswith('iron:')), '')
    out = p.stdout.strip().replace('\n', ' | ')
    return tag, ('MEMERR ' if 'Invalid' in p.stderr or 'ninitialised' in p.stderr else '') + f'rc={p.returncode} [{out}] {panic}'


def main():
    a = sys.argv[1:]
    ironc, work = os.path.abspath(a[0]), os.path.abspath(a[1])
    only, flags, jobs, vg, every, kinds = [], [], 4, False, False, list(KINDS)
    i = 2
    while i < len(a):
        if a[i] == '--only': only = a[i + 1].split(','); i += 2
        elif a[i] == '--flags': flags = a[i + 1].split(); i += 2
        elif a[i] == '-j': jobs = int(a[i + 1]); i += 2
        elif a[i] == '--vg': vg = True; i += 1
        elif a[i] == '--kinds': kinds = a[i + 1].split(','); i += 2
        elif a[i] == '--all': every = True; i += 1
        else: raise SystemExit('bad arg ' + a[i])
    os.makedirs(work, exist_ok=True)
    bases = [(s, r, k, c) for s in SUBJECTS for r in READERS for k in kinds for c in CHANGES
             if all(o in (s, r, k, c) for o in only)]
    cases = [b + (l,) for b in bases for l in ('only', 'spare')]
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        res = dict(ex.map(lambda c: run_one(ironc, work, c, flags, vg), cases))
    bad = stopped = 0
    for b in bases:
        o, p = (res['_'.join(b + (l,))] for l in ('only', 'spare'))
        why = None
        if 'is not refused' in o + p:
            why = 'is not refused with E0377'
        elif 'does not build' in o + p or 'MEMERR' in o + p:
            why = 'does not build, or a memory error'
        elif o != p:
            why = 'the layouts differ'
        if b[2] == 'nocopy' and b[3] == 'swap' and not why:
            stopped += 1
            if 'a part of a value that is in use was released' not in o or 'drop part' in o:
                why = 'does not stop before the drop block runs'
        bad += why is not None
        if why or every:
            print(f'{"_".join(b)}: {why or "ok"}\n   only : {o}\n   spare: {p}')
    if bad or not bases:
        print(f'iface_layout_match_matrix FAILED ({bad} of {len(bases)})')
        return 1
    print(f'iface_layout_match_matrix OK ({len(bases)} combinations in two layouts, {stopped} stop before a '
          f'drop block runs, {sum(map(refused, bases))} are refused and built without the checker)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
