#!/usr/bin/env python3
"""An assignment ends the value the place had, and its `drop` block may
change the list a view is of (#2614).

The flow of the views has one event for an assignment, the statement, and
only the types of the value that is stored were asked for their blocks:
`s = Quiet()` on a place of interface type, `e = E.None` and `d = null` ran
the block of the old value under a view, which then read freed memory.

One program for every

  value   what the place holds and what replaces it (VALUES)
  place   where it is (PLACES)

and, for three of the values and four of the places, for every

  view    what the view is of and how the block changes it (VIEWS)

`again__*` are two stores of a field in an `init` (AGAIN). Each is E0377 in
the unchecked mode and with --borrow-check=on and strict,
and, but for `again__*`, reads freed memory (valgrind) when it is built with
--no-borrow-check: no rejection is of a program that would have run clean. The programs of
CLEAN are the near misses: accepted in the three modes, and clean under
valgrind.

Usage: assign_drop_view_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
"""

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

PROGRAM = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var xs: [String] = [name(1), name(2)]
var other: [String] = [name(3)]
var text: String = name(7)
object Shelf {
    var items: [String]
    init() { self.items = [name(1), name(2)] }
}
var shelves: [Shelf] = [Shelf()]
func grow() { for i in range(100) { xs.push(name(i)) } }
func grow_text() { text = name(8) }
func grow_shelf() { shelves[0].items = [name(5)] }
interface Act { func act() }
object Grower impl Act {
    val k: Int
    init() { self.k = 0 }
    func act() { grow() }
}
val stored: func() -> Void = grow
interface Step { func run() }
interface Calm { func calm() }
object D impl Step {
    var n: Int
    init() { self.n = 0 }
    func run() { self.n += 1 }
    drop { @CHANGE }
}
object Holder impl Step {
    var d: D
    init() { self.d = D() }
    func run() { }
}
object Quiet impl Step, Calm {
    var n: Int
    init() { self.n = 0 }
    func run() { self.n += 1 }
    func calm() { }
}
object Still impl Calm {
    var n: Int
    init() { self.n = 1 }
    func calm() { }
}
enum E { Has(D), None }
enum G[T] { Some(T), Nothing }
@TOP
func main() {
@BODY
}
'''

# type, the value the place has, the value it is given
VALUES = {
    'iface': ('Step', 'D()', 'Quiet()'),
    'iface_part': ('Step', 'Holder()', 'Quiet()'),
    'enum': ('E', 'E.Has(D())', 'E.None'),
    'generic_enum': ('G[D]', 'G.Some(D())', 'G.Nothing'),
    'optional': ('D?', 'D()', 'null'),
    'optional_iface': ('Step?', 'D()', 'null'),
    'optional_iface_other': ('Step?', 'D()', 'Quiet()'),
    'optional_enum': ('E?', 'E.Has(D())', 'null'),
    'optional_shared': ('shared D?', 'shared D()', 'null'),
    'list_iface': ('[Step]', '[D()]', '[]'),
    'list_object': ('[D]', '[D()]', '[]'),
    'tuple': ('(Step, Int)', '(D(), 1)', '(Quiet(), 2)'),
    'array': ('[Step; 2]', '[D(), D()]', '[Quiet(), Quiet()]'),
}

# the change the `drop` block makes, the view, a read of it
VIEWS = {
    'list': ('grow()', 'val v = xs.view()', 'println(v[0].upper())'),
    'text': ('grow_text()', 'val v = text.bytes()', 'println("{v[0]} {v[3]}")'),
    'element': ('grow_shelf()', 'val v = shelves[0].items.view()', 'println(v[0].upper())'),
    'function_value': ('stored()', 'val v = xs.view()', 'println(v[0].upper())'),
    'iface_method': ('var a: Act = Grower()\n        a.act()', 'val v = xs.view()',
                     'println(v[0].upper())'),
}

HOLDER = 'object H {\n    var f: @T\n    init() { self.f = @A }\n@MORE}'

# declarations, the statements of main
PLACES = {
    'local': ('', 'var p: @T = @A\n@VIEW\np = @B\n@USE'),
    'global': ('var g: @T = @A', '@VIEW\ng = @B\n@USE'),
    'field': (HOLDER, 'var h = H()\n@VIEW\nh.f = @B\n@USE'),
    'element': ('', 'var l: [@T] = [@A]\n@VIEW\nl[0] = @B\n@USE'),
    'element_field': (HOLDER, 'var l = [H()]\n@VIEW\nl[0].f = @B\n@USE'),
    'shared_field': (HOLDER, 'val h = shared H()\n@VIEW\nh.f = @B\n@USE'),
    'var_param': ('func put(var p: @T) {\n@VIEW\np = @B\n@USE\n}', 'var p: @T = @A\nput(p)'),
    'self_field': (HOLDER.replace('@MORE', '    func go() {\n@VIEW\nself.f = @B\n@USE\n}\n'),
                   'var h = H()\nh.go()'),
    'callee': ('func put(var p: @T) { p = @B }', 'var p: @T = @A\n@VIEW\nput(p)\n@USE'),
    'view_param': ('func put(v: View[String], var p: @T) {\np = @B\n@USE\n}',
                   'var p: @T = @A\n@VIEW\nput(v, p)'),
    'branch': ('', 'var p: @T = @A\n@VIEW\nif xs.len() > 1 { p = @B }\n@USE'),
    'round': ('', 'var p: @T = @A\n@VIEW\nfor i in range(2) {\n@USE\nif i == 0 { p = @B }\n}'),
    'deferred_read': ('', 'var p: @T = @A\n@VIEW\ndefer @USE\np = @B'),
}

# A list cannot hold tuples.
NOT_WRITTEN = {('tuple', 'element')}

# name: (what the block does, declarations, the statements of main)
CLEAN = {
    'view_ended': ('grow()', '', 'var s: Step = D()\nval v = xs.view()\nprintln(v[0].upper())\n'
                   's = Quiet()'),
    'another_list': ('grow()', '', 'var s: Step = D()\nval v = other.view()\ns = Quiet()\n'
                     'println(v[0].upper())'),
    'not_an_implementor': ('grow()', '', 'var s: Calm = Quiet()\nval v = xs.view()\ns = Still()\n'
                           'println(v[0].upper())'),
    'optional_not_an_implementor': ('grow()', '', 'var s: Calm? = Quiet()\nval v = xs.view()\n'
                                    's = null\nprintln(v[0].upper())'),
    'block_changes_itself': ('self.n = 2', '', 'var s: Step = D()\nval v = xs.view()\n'
                             's = Quiet()\nprintln(v[0].upper())'),
    'payload_without_block': ('grow()', 'enum Z { A(Int), B }', 'var z = Z.A(1)\n'
                              'val v = xs.view()\nz = Z.B\nprintln(v[0].upper())'),
    'first_value_of_a_field': ('grow()', 'object K {\n    var s: Step\n    var e: E\n'
                               '    var o: Step?\n    init() {\nval v = xs.view()\n'
                               'self.s = Quiet()\nself.e = E.None\nself.o = null\n'
                               'println(v[0].upper())\n}\n}', 'val k = K()'),
}

# In error, as the store is not the first of its field. Not run without the
# rule: no store in an `init` ends the value the field had (#1758), so the
# block does not run there yet.
AGAIN = {
    'field_stored_again': 'self.s = D()\nval v = xs.view()\nself.s = Quiet()\n'
                          'println(v[0].upper())',
    'field_stored_in_a_loop': 'self.s = D()\nfor i in range(2) {\nval v = xs.view()\n'
                              'self.s = Quiet()\nprintln(v[0].upper())\n}',
}

MODES = (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict'])


def program(change, top, body):
    return PROGRAM.replace('@CHANGE', change).replace('@TOP', top).replace('@BODY', body)


def cells():
    """(name, source, is it an error)"""
    def cell(value, place, view):
        t, a, b = VALUES[value]
        change, take, use = VIEWS[view]
        top, body = PLACES[place]

        def fill(s):
            for key, text in (('@MORE', ''), ('@VIEW', take), ('@USE', use), ('@T', t),
                              ('@A', a), ('@B', b)):
                s = s.replace(key, text)
            return s
        return f'{value}__{place}__{view}', program(change, fill(top), fill(body)), True

    for value in VALUES:
        for place in PLACES:
            if (value, place) not in NOT_WRITTEN:
                yield cell(value, place, 'list')
    for value in ('iface', 'enum', 'optional'):
        for place in ('local', 'field', 'element', 'var_param'):
            for view in VIEWS:
                if view != 'list':
                    yield cell(value, place, view)
    for name, parts in CLEAN.items():
        yield 'clean__' + name, program(*parts), False
    for name, body in AGAIN.items():
        top = 'object K {\n    var s: Step\n    init() {\n' + body + '\n}\n}'
        yield 'again__' + name, program('grow()', top, 'val k = K()'), True


def run_cell(job):
    ironc, work, name, source, wrong = job
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(source)
    for mode in MODES:
        r = subprocess.run([ironc, 'check', *mode, path], capture_output=True, timeout=300)
        text = (r.stdout + r.stderr).decode(errors='replace')
        codes = {line[6:11] for line in text.splitlines() if line.startswith('error[')}
        if codes != ({'E0377'} if wrong else set()) or (r.returncode != 0) != wrong:
            return name, f'check {" ".join(mode) or "(default)"}: exit {r.returncode}, {codes}\n{text[-1200:]}'
    if name.startswith('again__') or not shutil.which('valgrind'):
        return name, None
    binary = os.path.join(work, name + '.bin')
    build = ['--no-borrow-check'] if wrong else []
    r = subprocess.run([ironc, 'build', '--borrow-check=off', *build, path, '-o', binary], capture_output=True, timeout=600)
    if r.returncode != 0:
        return name, 'build: ' + (r.stdout + r.stderr).decode(errors='replace')[-1200:]
    r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full', binary],
                       capture_output=True, timeout=300)
    os.remove(binary)
    text = (r.stdout + r.stderr).decode(errors='replace')
    # A view a function was given, or a function an implementor may run takes,
    # is pinned while the block runs (#2963): the program stops at the change.
    pinned = r.returncode != 0 and 'value changed while a view of it is in use' in text
    if wrong and not pinned and 'Invalid read' not in text:
        return name, f'rejected, and it reads no freed memory without the rule (exit {r.returncode})\n{text[-1200:]}'
    if not wrong and r.returncode != 0:
        return name, f'accepted, and it is not clean (exit {r.returncode})\n{text[-1200:]}'
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    a = ap.parse_args()
    work = a.keep or tempfile.mkdtemp(prefix='assign_drop_view_')
    os.makedirs(work, exist_ok=True)
    jobs = [(a.ironc, work, name, source, wrong) for name, source, wrong in cells() if a.only in name]
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for name, detail in ex.map(run_cell, jobs):
            if detail:
                failures.append(name)
                print(f'FAIL {name}: {detail}\n')
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    if failures or not jobs:
        print(f'assign_drop_view_matrix: {len(failures)} failures in {len(jobs)} programs')
        return 1
    note = '' if shutil.which('valgrind') else ', no valgrind'
    print(f'assign_drop_view_matrix OK ({len(jobs)} programs{note})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
