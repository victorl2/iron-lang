#!/usr/bin/env python3
"""A pointer into the value of a narrowed place, kept and read after the
place was left null or was given another value (#2995): where the place is,
what narrowed it, how the pointer is made and kept, and what is done to the
place before the pointer is read.

An optional place outlives the value in it, and so does a place of
interface type. A pointer into the value of an optional that a null check
narrowed is good while the storage lives and the place has held a value all
along; it then reads the value that is there. A pointer into an implementor
that an `is` test found is good until the place is given a value (manual
6.4). The program must stop with `stale pointer dereference` at the read
otherwise, never print the bytes of no value or of another implementor.

  test    opt       the place has type `Item?` and a null check narrowed it
          is        the place has type `Shape` and an `is` test narrowed it
          optis     the place has type `Shape?` and an `is` test narrowed it
  place   method    `self.f` in a method of a global object (for `is` and
                    `optis` the only field path the test narrows)
          local     `b.f` of a `var` local
          deep      `b.mid.f`, a field of an object in a field
          varparam  `b.f` of a `var` parameter
          slot      a `var` local that is itself the place. A pointer made
                    for a call lives for that call (manual 6.4), so `ret`,
                    `methodret`, `varret` and `object` stop at the read
                    whatever is assigned, unless nothing in the function
                    can assign the variable. (Not for `is`: there the
                    variable is typed as the implementor)
  use     whole     `val p: *Item = b.f` (E0270 for `slot`)
          part      `val p: *El = b.f.e`
          ret       the result of a function given `b.f.e` as a `*El`
          methodret the result of a method of `b.f.e` that returns a
                    pointer to a field of `self`
          varret    the result of a function given `b.f.e` as a `var`
                    parameter that returns a pointer to a field of it
          object    the pointer kept in a field of an object
          nested    the result of a call given to another call, with the
                    change as a later argument of that call
          during    the change made by the function the pointer is given to
                    (`method`, where the function reaches the place)
  change  null      the place is assigned null
          take      take()
          nullnew   null, then another value
          outer     what the place lies in is replaced by a value whose
                    place is null, or has another implementor
          other     another implementor (`is`, `optis`)
          value     another value of the same type
          outernew  what the place lies in is replaced by one that has a
                    value of the same type
          else      the same place of another object is changed
          none      nothing
  kind    (`is` and `optis`)
          small     the value is kept in the bytes of the place
          large     the implementor is large next to the other one, which is
                    where an interface value may keep it behind a pointer

One program per test, place and kind holds every use and change of it, one
function each, and is run once for each of them, under valgrind.

Usage: narrowed_ptr_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--keep DIR] [--no-valgrind] [--flag BUILD_FLAG] [--expect-broken]
--expect-broken: for a compiler without the fix; counts the cells built to
stop that do not stop and fails if none is found.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

STALE = 'stale pointer dereference'
# A value replaced while a call has it pinned stops at the write (#2849).
PINNED = 'an interface value was replaced while'
TESTS = ('opt', 'is', 'optis')
PLACES = ('method', 'local', 'deep', 'varparam', 'slot')
USES = ('whole', 'part', 'ret', 'methodret', 'varret', 'object', 'nested', 'during')
CHANGES = ('null', 'take', 'nullnew', 'outer', 'other', 'value', 'outernew', 'else', 'none')
KINDS = ('small', 'large')
CALL_ONLY = ('ret', 'methodret', 'varret', 'object')


def cell(test, place, use, change):
    """'stop', the number read, or None when the cell cannot be written."""
    if change in ('null', 'take', 'nullnew') and test == 'is':
        return None
    if change == 'other' and test == 'opt':
        return None
    # (An `is` test narrows no field of a `var`, and a variable whose
    # address is taken cannot be taken from, E0338.)
    if test != 'opt' and place in ('local', 'deep', 'varparam'):
        return None
    if place == 'slot' and (change in ('outer', 'outernew', 'take') or use == 'whole'):
        return None
    if use == 'during' and place != 'method':
        return None
    if place == 'slot' and (use == 'nested' or use in CALL_ONLY and
                            (test == 'optis' or change not in ('else', 'none'))):
        return 'stop'
    if change in ('null', 'take', 'nullnew', 'outer', 'other'):
        return 'stop'
    if change in ('value', 'outernew'):
        return 7 if test == 'opt' else 'stop'
    return 5


def program(test, place, kind):
    typ = {'opt': 'Item?', 'is': 'Shape', 'optis': 'Shape?'}[test]
    empty = 'Other()' if test == 'is' else 'null'
    pad = ''.join(f'    var p{i}: Int\n' for i in range(12)) if kind == 'large' else ''
    pad_init = ''.join(f'        self.p{i} = {i}\n' for i in range(12)) if kind == 'large' else ''
    out = [f"""-- generated by narrowed_ptr_matrix.py: {test} {place} {kind}
interface Shape {{ readonly func area() -> Int }}
object El {{
    var n: Int
    var name: String
    var xs: [Int]
    init(k: Int) {{
        self.n = k
        self.name = "name number long enough for the heap: {{k}}"
        self.xs = [k, k, k]
    }}
    func me() -> *El {{ return self }}
}}
object Item impl Shape {{
{pad}    var e: El
    init(k: Int) {{
{pad_init}        self.e = El(k)
    }}
    readonly func area() -> Int {{ return self.e.n }}
}}
object Other impl Shape {{
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    init() {{
        self.a = 6666
        self.b = 6666
        self.c = 6666
        self.d = 6666
    }}
    readonly func area() -> Int {{ return self.a }}
}}
object Mid {{
    var f: {typ}
    init(k: Int) {{
        self.f = {empty}
        if k != 0 {{ self.f = Item(k) }}
    }}
}}
object Keep {{
    var p: *El
    init(p: *El) {{ self.p = p }}
}}
func show(p: *El, n: Int) {{ println("{{p.name}} {{p.n}} {{p.xs.sum() + n}}") }}
func pass(p: *El) -> *El {{ return p }}
func vpass(var p: El) -> *El {{ return p }}
"""]
    w = out.append
    path = {'method': 'self.f', 'local': 'b.f', 'deep': 'b.mid.f', 'varparam': 'b.f', 'slot': 'b'}[place]
    holder = 'b.mid' if place == 'deep' else 'b'
    changes = {
        'null': '{p} = null',
        'take': 'val old = {p}.take()',
        'nullnew': '{p} = null\n    {p} = Item(7)',
        'outer': '{h} = Mid(0)',
        'other': '{p} = Other()',
        'value': '{p} = Item(7)',
        'outernew': '{h} = Mid(7)',
        'else': 'other.f = Item(9)\n    other.f = Other()' if test != 'opt' else 'other.f = null',
        'none': '',
    }
    w('var other: Mid = Mid(3)')
    w('var gm: Desk = Desk()')
    # The code that changes the place: a function, so that the test that
    # narrowed it is not ended by the text of the change.
    arg = {'method': '', 'local': 'var b: Mid', 'deep': 'var b: Desk', 'varparam': 'var b: Mid',
           'slot': f'var b: {typ}'}[place]
    give = '' if place == 'method' else 'b'
    for c in CHANGES:
        if c in ('null', 'take', 'nullnew') and test == 'is' or c == 'other' and test == 'opt' or \
                place == 'slot' and c in ('outer', 'outernew', 'take'):
            continue
        p = 'gm.mid.f' if place == 'method' else path
        h = 'gm.mid' if place == 'method' else holder
        w(f'func do_{c}({arg}) -> Int {{\n    {changes[c].format(p=p, h=h)}\n    return 0\n}}')
        w(f'func during_{c}(p: *El) {{\n    do_{c}({give})\n    show(p, 0)\n}}' if place == 'method' else '')
    cells = []
    methods, funcs = [], []
    for u in USES:
        for c in CHANGES:
            want = cell(test, place, u, c)
            if want is None:
                continue
            i = len(cells)
            do = f'do_{c}({give})'
            if place == 'slot' and test == 'opt':
                # assigned where it stands: the function itself writes it
                do = changes[c].format(p='b', h='').replace('\n', '\n        ')
            before = 'println("before")'
            body = {
                'whole': [f'val p: *Item = {path}', do, before, 'show(p.e, 0)'],
                'part': [f'val p: *El = {path}.e', do, before, 'show(p, 0)'],
                'ret': [f'val p = pass({path}.e)', do, before, 'show(p, 0)'],
                'methodret': [f'val p = {path}.e.me()', do, before, 'show(p, 0)'],
                'varret': [f'val p = vpass({path}.e)', do, before, 'show(p, 0)'],
                'object': [f'val k = Keep({path}.e)', do, before, 'show(k.p, 0)'],
                'nested': [f'show(pass({path}.e), do_{c}({give}))'],
                'during': [f'during_{c}({path}.e)'],
            }[u]
            test_text = f'{path} != null' if test == 'opt' else f'{path} is Item'
            first = '    println("before")\n' if u in ('nested', 'during') else ''
            text = first + f'    if {test_text} {{\n        ' + '\n        '.join(x for x in body if x) + '\n    }'
            if place == 'method':
                methods.append(f'func c{i}() {{\n{text}\n}}')
                call = f'gm.mid.c{i}()'
            elif place == 'varparam':
                funcs.append(f'func c{i}(var b: Mid) {{\n{text}\n}}')
                call = f'c{i}(gm.mid)'
            else:
                made = {'local': 'Mid(5)', 'deep': 'Desk()', 'slot': 'Item(5)'}[place]
                ann = f': {typ}' if place == 'slot' else ''
                funcs.append(f'func c{i}() {{\n    var b{ann} = {made}\n{text}\n}}')
                call = f'c{i}()'
            cells.append((f'{test}_{place}_{u}_{c}_{kind}', call, want))
    w('object Desk {\n    var mid: Mid\n    init() { self.mid = Mid(5) }\n}')
    text = '\n'.join(x for x in out if x)
    if methods:
        text = text.replace('        if k != 0 { self.f = Item(k) }\n    }\n',
                            '        if k != 0 { self.f = Item(k) }\n    }\n' + '\n'.join(methods) + '\n', 1)
    text += '\n' + '\n'.join(funcs) + '\nfunc main() {\n    val which = OS.env_or("CELL", "")\n'
    for i, (_, call, _w) in enumerate(cells):
        text += f'    if which == "{i}" {{ {call} }}\n'
    return 'import os\n' + text + '}\n', cells


def build(job):
    ironc, work, test, place, kind, flags = job
    name = f'{test}_{place}_{kind}'
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    src, cells = program(test, place, kind)
    path = os.path.join(d, name + '.iron')
    with open(path, 'w') as fh:
        fh.write(src)
    exe = os.path.join(d, name + '.bin')
    r = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe] + flags,
                       capture_output=True, text=True, timeout=300, cwd=d)
    return name, exe, cells, None if r.returncode == 0 else (r.stdout + r.stderr)[:1500]


def run_one(job):
    exe, index, name, want, valgrind = job
    cmd = (['valgrind', '-q', '--error-exitcode=77'] +
           (['--leak-check=full', '--errors-for-leak-kinds=definite'] if want != 'stop' else []) if valgrind else []) + [exe]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=dict(os.environ, CELL=str(index)))
    # (what is not freed when the program stops is no leak)
    memory = any(line.startswith('==') and ('Invalid' in line or 'uninitialised' in line)
                 for line in r.stderr.splitlines())
    detail = f'exit {r.returncode}: {r.stdout[-200:]!r} {r.stderr[:500]!r}'
    if want == 'stop':
        stopped = STALE in r.stderr or ('_during_' in name and PINNED in r.stderr)
        good = r.returncode in (134, -6) and stopped and r.stdout == 'before\n' and not memory
        return name, 'ok' if good else 'not stopped', detail
    text = f'before\nname number long enough for the heap: {want} {want} {want * 3}\n'
    return name, 'ok' if r.returncode == 0 and r.stdout == text else 'wrong run', detail


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--flag', action='append', default=[], help='given to `ironc build` (--flag=--release)')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    valgrind = not a.no_valgrind and shutil.which('valgrind') is not None
    if not a.no_valgrind and not valgrind:
        print('narrowed_ptr_matrix SKIPPED (no valgrind)')
        return 0
    work = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp(prefix='narrowed_ptr_matrix_')
    failed, jobs = [], []
    stops = broken = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        programs = [(os.path.abspath(a.ironc), work, t, p, k, a.flag)
                    for t in TESTS for p in PLACES for k in KINDS
                    if (t == 'opt' and k == 'small') or (t != 'opt' and p == 'method') or (t == 'optis' and p == 'slot')]
        for name, exe, cells, error in pool.map(build, programs):
            if error:
                failed.append((name, 'build', error))
                continue
            for i, (cname, _, want) in enumerate(cells):
                if a.only in cname:
                    stops += want == 'stop'
                    jobs.append((exe, i, cname, want, valgrind))
        for name, status, detail in pool.map(run_one, jobs):
            if status == 'not stopped' and a.expect_broken:
                broken += 1
            elif status != 'ok':
                failed.append((name, status, detail))
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for name, status, detail in failed:
        print(f'FAIL {name}: {status}: {detail}')
    if a.expect_broken:
        print(f'narrowed_ptr_matrix: {broken} of {stops} cells built to stop do not stop, '
              f'{len(failed)} other failures')
        return 0 if broken > 0 and not failed else 1
    if failed or (not a.only and len(jobs) < 400):
        print(f'narrowed_ptr_matrix FAILED: {len(failed)} failures, {len(jobs)} cells')
        return 1
    print(f'narrowed_ptr_matrix OK ({stops} stop, {len(jobs) - stops} run as computed)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
