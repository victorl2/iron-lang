#!/usr/bin/env python3
"""A view given to a function of a library, or held across one (#2963).

The program that links a library may have a function value run what the
library gives it, and the library runs function values of the program. So a
library is compiled as if a function value ran each of its public functions:
each pins the views it reads after a change, and the program pins its own.
Every program is built against the archive and the stub of the library, with
the rule waived, and runs under valgrind: it stops at the pin before freed
memory is read, or prints what it should. A function that has read the view
before it makes the change stops nothing.

Usage: library.py BUILD_DIR [-j N]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIB = '''pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub object Book {
    pub var pages: [String]
    pub init() { self.pages = [name(1), name(2)] }
}
pub var pages: [String] = [name(1), name(2)]
pub var count = 0
pub func tick() { count += 1 }
pub func reset() { pages = [name(4)] }
pub func grow() { for i in range(80) { pages.push(name(i)) } }
pub func turn(b: shared Book) { b.pages = [name(3)] }
pub func reads_first(v: View[String]) {
    println(v[0])
    pages = [name(3)]
}
pub func assigns(v: View[String]) {
    pages = [name(3)]
    println(v[0])
}
pub func behind(v: View[String], b: shared Book) {
    b.pages = [name(3)]
    println(v[0])
}
pub func behind_read_first(v: View[String], b: shared Book) {
    println(v[0])
    b.pages = [name(3)]
}
func inner(v: View[String]) {
    grow()
    println(v[0])
}
pub func deeper(v: View[String]) { inner(v) }
pub func hold(v: View[String], f: func() -> Void) {
    f()
    println(v[0])
}
pub func twice(f: func() -> Void) {
    f()
    f()
}
pub func through(v: View[String], b: shared Book, f: func(View[String], shared Book) -> Void) { f(v, b) }
'''

# The body of `main`, whether it stops, and whether a default check accepts it.
CASES = {
    'read_first': ('reads_first(pages.view())', False, None),
    'read_first_value': ('var f = reads_first\n    f(pages.view())', False, None),
    'assigns_value': ('var f = assigns\n    f(pages.view())', True, None),
    'deeper_value': ('var f = deeper\n    f(pages.view())', True, None),
    'behind_value': ('val b = shared Book()\n    var f = behind\n    f(b.pages.view(), b)', True, True),
    'behind_given': ('val b = shared Book()\n    through(b.pages.view(), b, behind)', True, None),
    'behind_first_value': ('val b = shared Book()\n    var f = behind_read_first\n    f(b.pages.view(), b)',
                           False, True),
    'behind_other_value': ('val b = shared Book()\n    val o = shared Book()\n    var f = behind\n'
                           '    f(b.pages.view(), o)', False, True),
    'hold_reset': ('hold(pages.view(), reset)', True, None),
    'hold_tick': ('hold(pages.view(), tick)', False, None),
    'hold_local': ('var mine: [String] = [name(7)]\n    hold(mine.view(), reset)', False, None),
    'held_here': ('val v = pages.view()\n    twice(reset)\n    println(v[0])', True, None),
    'held_here_tick': ('val v = pages.view()\n    twice(tick)\n    println(v[0])', False, None),
}
STOP = 'value changed while a view of it is in use'


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors='replace', timeout=300, **kw)


def main():
    build = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    ironc = os.path.join(build, 'ironc')
    if not shutil.which('valgrind'):
        print('view_value_pins_library SKIPPED (no valgrind)')
        return
    with tempfile.TemporaryDirectory(prefix='iron-view-pins-') as work:
        books = os.path.join(work, 'books')
        os.makedirs(os.path.join(books, 'src'))
        with open(os.path.join(books, 'iron.toml'), 'w') as f:
            f.write('[package]\nname = "books"\nversion = "0.1.0"\ntype = "lib"\n')
        with open(os.path.join(books, 'src', 'lib.iron'), 'w') as f:
            f.write(LIB)
        env = dict(os.environ, PATH=build + os.pathsep + os.environ['PATH'], IRON_OFFLINE='1')
        p = run([os.path.join(build, 'iron'), 'build', '--borrow-check=off'], cwd=books, env=env)
        stub_path = os.path.join(books, 'target', 'books.iron-stub')
        if p.returncode or not os.path.exists(stub_path):
            sys.exit(f'FAIL: the library does not build\n{p.stdout}')
        with open(stub_path) as f:
            stub = f.read()

        def one(name):
            body, stops, accepted = CASES[name]
            packed, exe = os.path.join(work, name + '.packed.iron'), os.path.join(work, name)
            with open(packed, 'w') as f:
                f.write(f'-- @file: "books.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n'
                        f'{stub}-- @file: "app.iron" @line: 1\nfunc main() {{\n    {body}\n}}\n')
            if accepted:
                c = run([ironc, 'check', '--borrow-check=off', '--packed-source', packed])
                if c.returncode:
                    return f'{name}: an unchecked check rejects it\n{c.stdout[-600:]}'
            b = run([ironc, 'build', '--no-borrow-check', '--packed-source', packed,
                     '-L' + os.path.join(books, 'target'), '-lbooks', '-o', exe], cwd=work)
            if b.returncode:
                return f'{name}: does not build\n{b.stdout[-600:]}'
            r = run(['sh', '-c', 'ulimit -c 0; exec valgrind -q --error-exitcode=77 "$0"', exe])
            if re.search(r'Invalid (read|write)', r.stdout):
                return f'{name}: reads freed memory\n{r.stdout[-900:]}'
            if (STOP in r.stdout) != stops or (r.returncode == 0) == stops:
                return f'{name}: exit {r.returncode}, expected it to {"stop" if stops else "run"}\n{r.stdout[-600:]}'
            if not stops and 'name number' not in r.stdout:
                return f'{name}: printed nothing'
            return None

        with ThreadPoolExecutor(jobs) as pool:
            bad = [b for b in pool.map(one, CASES) if b]
    if bad:
        sys.exit('\n'.join(['FAIL', *bad]))
    print(f'view_value_pins_library OK ({len(CASES)} programs)')


if __name__ == '__main__':
    main()
