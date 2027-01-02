#!/usr/bin/env python3
"""What a function of a library holds while it changes something under another
name, read through the stub of the library (#1770, #1760).

The stub states it (`//iron:clashes`): a loop or a view the function holds
while it changes a global or runs a function it is given. A check of the
program against the stub must give the verdict the same program gets with the
source of the library in it, in the three modes. Until then the program was
accepted, and with a view it read freed memory in a build without the checker.

Each case has the verdict with the checker off and the one with the checker on.
Every program that is rejected is built with `--no-borrow-check` against the
archive and must fail when it runs: an invalid read, or the stop of a loop
whose list changes. The accepted ones must run clean. (With valgrind.)

Usage: cases.py BUILD_DIR [-j N]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIB = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub object El {
    pub var items: [String]
    pub init(i: Int) { self.items = [name(i)] }
    pub func own(f: func() -> Void) {
        for s in self.items {
            f()
            println(s)
        }
    }
}
pub object Book {
    pub var pages: [String]
    pub var other: [String]
    pub init() {
        self.pages = [name(1), name(2)]
        self.other = [name(3)]
    }
    pub func show(f: func() -> Void) {
        val v = self.pages.view()
        f()
        println(v[0])
    }
    pub func turns(f: func() -> Void) {
        for p in self.pages {
            f()
            println(p)
        }
    }
}
pub interface Walker { func walk(var o: Book) }
pub object W1 impl Walker {
    pub var n: Int
    pub init() { self.n = 0 }
    pub func walk(var o: Book) {
        for p in o.pages {
            reset()
            println(p)
        }
    }
}
pub var book: Book = Book()
pub val hbook: shared Book = shared Book()
pub var rows: [El] = [El(1), El(2)]
pub object Shelf {
    pub var els: [El]
    pub var spare: [String]
    pub init(i: Int) {
        self.els = [El(i)]
        self.spare = [name(i)]
    }
}
pub var shelves: [Shelf] = [Shelf(1), Shelf(2)]
pub var others: [Shelf] = [Shelf(3)]
pub var text: String = name(5)
var hidden: [String] = [name(8)]

pub func grow() { book.pages.push(name(4)) }
pub func reset() { book.pages = [name(4)] }
pub func reset_other() { book.other = [name(4)] }
pub func set_page() { book.pages[0] = name(6) }
pub func reitem() { rows[0].items[0] = name(9) }
pub func rerow() { rows[0].items = [name(9)] }
pub func rehidden() { hidden = [name(7)] }
pub func retext() { text = name(3) }
-- A writable view of a list in an element, and what is written through it (#2906).
pub func els_mut(var p: [Shelf]) -> ViewMut[El] { return p[0].els.view_mut() }
pub func refill(m: ViewMut[El]) { m[0].items = [name(9)] }
pub func fill_first(var p: [Shelf]) { refill(els_mut(p)) }
pub func fill_shelf() { refill(els_mut(shelves)) }
pub func holds_el(m: ViewMut[El]) {
    val v = shelves[0].els[0].items.view()
    m[0].items = [name(9)]
    println(v[0])
}
-- The same through a view parameter that the function assigns (#3198).
pub func refill_on(var m: ViewMut[El]) {
    m[0].items = [name(9)]
    m = m.slice(0, 1)
}
pub func holds_el_on(var m: ViewMut[El]) {
    val v = shelves[0].els[0].items.view()
    refill_on(m)
    println(v[0])
}
pub func holds_first(var p: [Shelf]) {
    val v = shelves[0].els[0].items.view()
    fill_first(p)
    println(v[0])
}

pub func fwalk(var o: Book) {
    for p in o.pages {
        book.pages = [name(4)]
        println(p)
    }
}
pub func relay(var o: Book) { fwalk(o) }
pub func hwalk(o: shared Book) {
    for p in o.pages {
        hbook.pages = [name(4)]
        println(p)
    }
}
pub func each(f: func() -> Void) {
    for p in book.pages {
        f()
        println(p)
    }
}
pub func each_relay(f: func() -> Void) { each(f) }
pub func use(e: El) {
    val b = e.items[0].bytes()
    reitem()
    println("{b[0]}")
}
pub func hold(e: El, f: func() -> Void) {
    val b = e.items[0].bytes()
    f()
    println("{b[0]}")
}
pub func showall(v: View[String], f: func() -> Void) {
    f()
    println(v[0])
}
pub func reset_h() { hbook.pages = [name(4)] }
pub func showhidden(f: func() -> Void) {
    val v = hidden.view()
    f()
    println(v[0])
}
pub func assigns(v: View[String]) {
    book.pages = [name(3)]
    println(v[0])
}
pub func retexts(b: View[UInt8]) {
    text = name(3)
    println("{b[0]}")
}
pub object Desk {
    pub val shop: shared Book
    pub init(s: shared Book) { self.shop = s }
}
pub func turn(o: shared Book) { o.pages = [name(4)] }
pub func get() -> shared Book { return hbook }
pub func hg(f: func() -> Void) { hbook.show(f) }
pub func hcy(x: shared Book, q: func(shared Book) -> Void) {
    x.show(func() { q(x) })
}
pub func top_field(r: func(func() -> Void) -> Void, d: Desk) {
    r(func() { turn(d.shop) })
}
pub func top_param(r: func(func() -> Void) -> Void, q: func(shared Book) -> Void, d: Desk) {
    r(func() { q(d.shop) })
}
pub func top_call(r: func(func() -> Void) -> Void) { r(func() { turn(get()) }) }
pub func ap1(q: func(shared Book) -> Void, o: shared Book) { q(o) }
pub func top_helper(r: func(func() -> Void) -> Void, q: func(shared Book) -> Void, o: shared Book) {
    r(func() { ap1(func(h: shared Book) { q(h) }, o) })
}
pub func beside_field(r: func(shared Book, func(shared Book) -> Void) -> Void, d: Desk) {
    r(d.shop, func(k: shared Book) { reset_h() })
}
pub func beside_made(r: func(shared Book, func(shared Book) -> Void) -> Void) {
    r(shared Book(), func(k: shared Book) { reset_h() })
}
-- A loop over a list behind a handle, and one that gives the function what it
-- is over (#2130).
pub func each_of(o: shared Book, f: func() -> Void) {
    for p in o.pages {
        f()
        println(p)
    }
}
pub var vbook: shared Book = shared Book()
pub func each_vbook(f: func() -> Void) { vbook.turns(f) }
pub func renew() {
    vbook = shared Book()
    vbook.pages.clear()
}
pub func each_with(o: shared Book, q: func(shared Book) -> Void) {
    for p in o.pages {
        ap1(q, o)
        println(p)
    }
}
pub func each_own(q: func(shared Book) -> Void) {
    val n = shared Book()
    for p in n.pages {
        q(n)
        println(p)
    }
}
pub interface Turn { readonly func turn() }
pub object Renew impl Turn {
    pub var n: Int
    pub init() { self.n = 0 }
    pub readonly func turn() { rows[0].items = [name(4)] }
}
pub object Still impl Turn {
    pub var n: Int
    pub init() { self.n = 0 }
    pub readonly func turn() {}
}
var turner: Turn = Renew()
func turned() { turner.turn() }
pub func walk_rows(var l: [El]) {
    for e in l {
        turned()
        println(e.items[0])
    }
}
pub func walk_rows_first(var l: [El]) {
    for e in l {
        println(e.items[0])
        turned()
    }
}
pub func rows_then(f: func() -> Void) {
    for e in rows {
        f()
        println(e.items[0])
    }
}
pub func rows_first(f: func() -> Void) {
    for e in rows {
        println(e.items[0])
        f()
    }
}
pub func rows_first_relay(f: func() -> Void) { rows_first(f) }
pub func run_turn() { turned() }
pub func setview(var dst: View[String], src: View[String]) { dst = src }
pub func reads_first(v: View[String]) {
    println(v[0])
    book.pages = [name(3)]
}
'''

OK, NO = 'ok', 'E0377'
# One element more fits in the buffer the list has: the loop goes on.
# And a value given to a call into a library is copied, since neither side
# sees whether the other takes a lock (#3098): the call reads it as it was.
RUNS = {'loop_calls_grows', 'view_by_value', 'view_by_value_calls_named', 'view_by_value_calls_lambda'}
# name: (declarations, body of main, with the checker off, with the checker on)
CASES = {
    # A loop: it stops at run time, so only the checker says it before.
    'loop_var_param': ('', 'fwalk(book)', OK, NO),
    'loop_var_param_relayed': ('', 'relay(book)', OK, NO),
    'loop_handle_param': ('', 'hwalk(hbook)', OK, NO),
    'loop_interface': ('', 'W1().walk(book)', OK, NO),
    'loop_calls_named': ('', 'each(reset)', OK, NO),
    'loop_calls_lambda': ('', 'each(func() { reset() })', OK, NO),
    'loop_calls_relayed': ('', 'each_relay(reset)', OK, NO),
    'loop_calls_own': ('func f() { book.pages = ["x"] }\n', 'each(f)', OK, NO),
    'loop_calls_grows': ('', 'each(grow)', OK, NO),
    'loop_of_method': ('', 'rows[0].own(func() { rerow() })', OK, NO),
    # The list is behind a handle, or the function changes its parameter (#2130).
    'loop_behind_handle': ('', 'val h = shared Book()\n    each_of(h, func() { h.pages.clear() })', OK, NO),
    'loop_behind_handle_other': ('', 'val h = shared Book()\n    val o = shared Book()\n'
                                 '    each_of(h, func() { o.pages.clear() })', OK, OK),
    'loop_behind_handle_given': ('func f() { vbook.pages.clear() }\n', 'each_vbook(f)', OK, NO),
    'loop_behind_handle_given_moved': ('', 'val keep = vbook\n    each_vbook(renew)\n    println("{keep.pages.len()}")', OK, OK),
    'loop_behind_handle_given_lambda': ('', 'each_vbook(func() { vbook.pages.clear() })', OK, NO),
    'loop_behind_handle_given_lambda_moved': ('', 'val keep = vbook\n    each_vbook(func() {\n        vbook = shared Book()\n'
                                              '        vbook.pages.clear()\n    })\n    println("{keep.pages.len()}")', OK, OK),
    'loop_fills_parameter': ('', 'each_with(shared Book(), turn)', OK, NO),
    'loop_fills_parameter_lambda': ('', 'val h = shared Book()\n    each_with(h, func(o: shared Book) { o.pages.clear() })', OK, NO),
    'loop_fills_parameter_near': ('func f(o: shared Book) { o.other.clear() }\n', 'val h = shared Book()\n    each_with(h, f)', OK, OK),
    'loop_own_object': ('', 'each_own(turn)', OK, NO),
    'loop_own_object_near': ('func f(o: shared Book) { o.other.clear() }\n', 'each_own(f)', OK, OK),
    # An element changed through an interface under another name (#2856).
    'loop_element_interface': ('', 'walk_rows(rows)', OK, NO),
    'near_loop_element_interface': ('', 'var l: [El] = [El(3)]\n    walk_rows(l)', OK, OK),
    'near_loop_element_interface_read_first': ('', 'walk_rows_first(rows)', OK, OK),
    'loop_element_interface_given': ('', 'rows_then(run_turn)', OK, NO),
    'near_loop_element_interface_given_read_first': ('', 'rows_first(run_turn)', OK, OK),
    'near_loop_element_interface_given_relayed': ('', 'rows_first_relay(run_turn)', OK, OK),
    # A view: nothing stops it, so every build says it.
    'view_by_value': ('', 'use(rows[0])', NO, NO),
    'view_by_value_calls_named': ('', 'hold(rows[0], reitem)', NO, NO),
    'view_by_value_calls_lambda': ('', 'hold(rows[0], func() { reitem() })', NO, NO),
    'view_param_calls': ('', 'showall(book.pages.view(), reset)', NO, NO),
    'view_param_calls_own': ('func f() { book.pages = ["x"] }\n',
                             'showall(book.pages.view(), f)', NO, NO),
    'view_param_assigned': ('', 'assigns(book.pages.view())', NO, NO),
    'view_param_text': ('', 'retexts(text.bytes())', NO, NO),
    'view_of_receiver': ('', 'hbook.show(func() { reset_h() })', NO, NO),
    'view_kept_in_var_param': ('', 'var ys: [String] = ["a"]\n    var r = ys.view()\n    setview(r, book.pages.view())\n'
                               '    reset()\n    println(r[0])', NO, NO),
    'near_view_kept_in_var_param': ('', 'var ys: [String] = ["a"]\n    var r = ys.view()\n    setview(r, book.other.view())\n'
                                    '    reset()\n    println(r[0])', OK, OK),
    'view_private_global': ('', 'showhidden(rehidden)', NO, NO),
    'view_private_global_handed_on': ('func g(f: func() -> Void) { showhidden(f) }\n', 'g(rehidden)',
                                      NO, NO),
    # A write through a writable view that a function returned (#2906).
    'write_through_result': ('', 'holds_el(els_mut(shelves))', NO, NO),
    'write_through_result_in_callee': ('', 'holds_first(shelves)', NO, NO),
    'write_through_result_changes': ('func keep(v: View[String]) {\n    fill_shelf()\n    println(v[0])\n}\n',
                                     'keep(shelves[0].els[0].items.view())', NO, NO),
    'write_through_result_changes_param': (
        'func keep(var l: [Shelf]) {\n    val v = shelves[0].els[0].items.view()\n    fill_first(l)\n'
        '    println(v[0])\n}\n', 'keep(shelves)', NO, NO),
    'near_write_through_result': ('', 'holds_el(els_mut(others))', OK, OK),
    'near_write_through_result_in_callee': ('', 'holds_first(others)', OK, OK),
    'near_write_through_result_changes': (
        'func keep(v: View[String]) {\n    fill_shelf()\n    println(v[0])\n}\n',
        'keep(shelves[0].spare.view())', OK, OK),
    # A write through a view parameter that the function assigns (#3198).
    'write_through_assigned': (
        'func go() {\n    var m = shelves[0].els.view_mut()\n    holds_el_on(m)\n}\n', 'go()', NO, NO),
    'write_through_assigned_changes': (
        'func keep(var m: ViewMut[El]) {\n    val v = shelves[0].els[0].items.view()\n'
        '    refill_on(m)\n    println(v[0])\n}\n'
        'func go() {\n    var m = shelves[0].els.view_mut()\n    keep(m)\n}\n', 'go()', NO, NO),
    'near_write_through_assigned': (
        'func go() {\n    var m = others[0].els.view_mut()\n    holds_el_on(m)\n}\n', 'go()', OK, OK),
    # A change behind a handle without a name (#2909), under a view behind a
    # global handle: every build. Where the holder is given its handle beside
    # the function the change may be of another object: the checker says it,
    # and a build without the checker stops at the pin of the view (#2963).
    'given_field': ('', 'top_field(hg, Desk(hbook))', NO, NO),
    'given_param': ('', 'top_param(hg, turn, Desk(hbook))', NO, NO),
    'given_call': ('', 'top_call(hg)', NO, NO),
    'given_beside_field': ('', 'beside_field(hcy, Desk(hbook))', OK, NO),
    'given_helper': ('', 'top_helper(hg, turn, hbook)', NO, NO),
    # Right programs, each one step from a case above.
    'near_given_field': ('func leave(o: shared Book) { println("{o.pages.len()}") }\n',
                         'top_param(hg, leave, Desk(hbook))', OK, OK),
    'near_given_helper': ('', 'top_helper(hg, turn, shared Book())', OK, OK),
    'near_given_beside_made': ('', 'beside_made(hcy)', OK, OK),
    'near_loop_other_object': ('', 'var b: Book = Book()\n    fwalk(b)', OK, OK),
    'near_loop_other_handle': ('', 'hwalk(shared Book())', OK, OK),
    'near_loop_other_list': ('', 'each(reset_other)', OK, OK),
    'near_loop_other_lambda': ('', 'each(func() { reset_other() })', OK, OK),
    'near_view_fresh_value': ('', 'use(El(4))', OK, OK),
    'near_view_other_list': ('', 'showall(book.other.view(), reset)', OK, OK),
    'near_view_own_handle': ('', 'val a = shared Book()\n    a.show(func() { reset_h() })', OK, OK),
    'near_view_other_call': ('', 'showhidden(reset)', OK, OK),
    'near_view_read_first': ('', 'reads_first(book.pages.view())', OK, OK),
    # A view of the list reads the element that is there now.
    'near_view_element_set': ('', 'showall(book.pages.view(), set_page)', OK, OK),
}


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors='replace', timeout=300, **kw)


def verdict(p):
    codes = set(re.findall(r'error\[(E\d+)\]', p.stdout))
    if p.returncode == 0 and not codes:
        return OK
    return ','.join(sorted(codes)) or f'exit {p.returncode}: {p.stdout[-300:]}'


# The types of a vendored package are declared in the stub too: what a
# function holds behind a handle to one of them is stated as well.
VENDORED = '''pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub object Bk {
    pub var xs: [String]
    pub init() { self.xs = [name(1)] }
}
'''
OVER_VENDORED = '''pub val hb: shared Bk = shared Bk()
pub var hs: [shared Bk] = [hb]
pub func turn(b: shared Bk) { b.xs = [name(3)] }
func hold(v: View[String], d: shared Bk, f: func(shared Bk) -> Void) {
    f(d)
    println(v[0])
}
pub func lent(f: func(shared Bk) -> Void) { hold(hb.xs.view(), hb, f) }
pub func behind(v: View[String]) {
    hs[0].xs = [name(4)]
    println(v[0])
}
'''


def wide(n):
    """A library with a function whose line is longer than the 8 KB the lexer
    keeps of a comment: the last item is the view it holds while it runs the
    function it is given."""
    fields = [f'field_number_{i}' for i in range(n)]
    out = ['func name(i: Int) -> String { return "name number {i} long enough for the heap" }',
           'pub object Wide {', *(f'    pub var {f}: [String]' for f in fields), '    pub init() {',
           *(f'        self.{f} = [name(1)]' for f in fields), '    }', '}',
           'pub var all: Wide = Wide()',
           'pub func each(var o: Wide, v: View[String], f: func() -> Void) {']
    for i, f in enumerate(fields):
        out += [f'    for x in o.{f} {{', f'        all.{fields[(i * 7 + 1) % n]} = [name(2)]',
                '        println(x)', '    }']
    return '\n'.join(out + ['    f()', '    println(v[0])', '}', ''])


def build_library(build, work, source, vendored=None):
    """The stub of the library `books` in the new directory `work`."""
    os.makedirs(os.path.join(work, 'src'))
    with open(os.path.join(work, 'iron.toml'), 'w') as f:
        f.write('[package]\nname = "books"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(work, 'src', 'lib.iron'), 'w') as f:
        f.write(source)
    if vendored:
        os.makedirs(os.path.join(work, 'vendor', 'names', 'src'))
        with open(os.path.join(work, 'vendor', 'names', 'src', 'names.iron'), 'w') as f:
            f.write(vendored)
    env = dict(os.environ, PATH=build + os.pathsep + os.environ['PATH'])
    p = run([os.path.join(build, 'iron'), 'build', '--borrow-check=off'], cwd=work, env=env)
    path = os.path.join(work, 'target', 'books.iron-stub')
    if p.returncode or not os.path.exists(path):
        sys.exit(f'FAIL: the library does not build\n{p.stdout}')
    with open(path) as f:
        return f.read()


def forwarding(ironc, work, bad):
    """A callback changes a private list across library boundaries (#3767).
    The two libraries have different lists with the same name. Derive the
    verdict from which library owns each end, independent of file names."""
    def pack(stubs, text):
        parts = [f'-- @file: "part{i}.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n{stub}'
                 for i, stub in enumerate(stubs)]
        path = os.path.join(work, 'packed.iron')
        with open(path, 'w') as f:
            f.write(''.join(parts) + '-- @file: "app.iron" @line: 1\n' + text + '\n')
        return path

    def archive(name, source, *stubs):
        p = run([ironc, 'build', '--packed-source', '--emit-archive', '--pkg-name', name,
                 pack(stubs, source), '-o', f'lib{name}.a'], cwd=work)
        if p.returncode:
            sys.exit(f'FAIL: building {name}\n{p.stdout}')
        with open(os.path.join(work, name + '.iron-stub')) as f:
            stub = f.read()
        # Only the forwarding functions and the archive's own markers.
        # A writer before #3074 repeats its input declarations too.
        imported = set(re.findall(r'pub func (\w+)', ''.join(stubs)))
        return '\n\n'.join(block for block in stub.split('\n\n')
                           if imported.isdisjoint(re.findall(r'pub func (\w+)', block)))

    libs = [archive(name, f'''var hidden: [String] = ["before"]
pub func reset_{name}() {{ hidden = ["after"] }}
pub func show_{name}(f: func() -> Void) {{
    val v = hidden.view()
    f()
    println(v[0])
}}''') for name in ('left', 'right')]
    # The stub cannot name Bag[Int], so the changes of `mixed` are not all
    # listed (no `exact`). The list it replaces in `left` still counts.
    high = archive('high', '''object Bag[T] {
    var xs: [T]
    init(x: T) { self.xs = [x] }
}
var bags: [shared Bag[Int]] = [shared Bag[Int](1)]
pub func forward(f: func() -> Void) { show_left(f) }
pub func replace() { reset_right() }
pub func mixed() {
    bags[0].xs = [2]
    reset_left()
}''', *libs)
    line = re.search(r'//iron:clashes (.*)\n(?://.*\n)*pub func mixed', high)
    if not line or 'exact;' in line[1]:
        bad.append('mixed: the stub lists every change, so the case tests nothing')
    # The next archive has only the intermediate stub at build time.
    top = archive('top', '''pub func again(f: func() -> Void) { forward(f) }
pub func mixed_again() { mixed() }''', high)
    for show, reset, expected in (('again', 'reset_left', NO), ('again', 'reset_right', OK),
                                  ('forward', 'reset_left', NO), ('forward', 'reset_right', OK),
                                  ('show_left', 'replace', OK), ('show_right', 'replace', NO),
                                  ('forward', 'mixed', NO), ('show_right', 'mixed', OK),
                                  ('again', 'mixed_again', NO), ('show_right', 'mixed_again', OK)):
        call = f'{show}({reset})'
        for stubs in ([*libs, high, top], [top, high, *reversed(libs)]):
            path = pack(stubs, f'func main() {{ {call} }}')
            for mode in ('off', 'on', 'strict'):
                got = verdict(run([ironc, 'check', '--borrow-check=' + mode, '--packed-source', path]))
                if got != expected:
                    bad.append(f'{call} {mode}: {got}, expected {expected}')


def main():
    build = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    ironc = os.path.join(build, 'ironc')
    valgrind = shutil.which('valgrind')
    OFF = ['--borrow-check=off']
    bad = []
    with tempfile.TemporaryDirectory(prefix='iron-stub-clashes-') as work:
        forwarding(ironc, work, bad)
        stub = build_library(build, os.path.join(work, 'books'), LIB)

        def pack(name, stub_text, text):
            path = os.path.join(work, name + '.packed.iron')
            with open(path, 'w') as f:
                f.write(f'-- @file: "books.iron-stub" @line: 1 @lines: {stub_text.count(chr(10))}\n'
                        f'{stub_text}-- @file: "app.iron" @line: 1\n{text}')
            return path

        def check(flags, *where):
            return verdict(run([ironc, 'check', *flags, *where]))

        def one(name):
            decl, body, default, checked = CASES[name]
            text = f'{decl}func main() {{\n    {body}\n}}\n'
            packed, whole = pack(name, stub, text), os.path.join(work, name + '.whole.iron')
            with open(whole, 'w') as f:
                f.write(LIB + text)
            out = []
            for flags, want in ((OFF, default), (['--borrow-check=on'], checked),
                                (['--borrow-check=strict'], checked)):
                mode = flags[0]
                for how, got in (('stub', check(flags, '--packed-source', packed)),
                                 ('source', check(flags, whole))):
                    if got != want:
                        out.append(f'{name} [{mode}]: {how} {got}, expected {want}')
            if valgrind:
                exe = os.path.join(work, name)
                b = run([ironc, 'build', '--no-borrow-check', '--packed-source', packed,
                         '-L' + os.path.join(work, 'books', 'target'), '-lbooks', '-o', exe], cwd=work)
                if b.returncode:
                    return out + [f'{name}: does not build: {b.stdout[-300:]}']
                r = run([valgrind, '-q', '--error-exitcode=9', exe])
                fails = r.returncode != 0
                if fails != (checked == NO and name not in RUNS):
                    out.append(f'{name}: ran with exit {r.returncode}, verdict {checked}\n'
                               f'{r.stdout[-600:]}')
            return out

        with ThreadPoolExecutor(jobs) as pool:
            for out in pool.map(one, CASES):
                bad += out

        # A line that cannot be read is an error, and never "holds nothing".
        text = 'func main() { use(rows[0]) }\n'
        for what, edit in (('a root', ('while=global(rows)', 'while=nowhere(rows)')),
                           ('a mark', (':ro', ':rq')),
                           ('a missing end', ('; exact;', ' exact;')),
                           ('a parameter', ('param(0)', 'param(7)'))):
            edited = '\n'.join(l.replace(*edit) if '//iron:clashes ' in l else l
                               for l in stub.split('\n'))
            if edited == stub:
                bad.append(f'malformed ({what}): nothing to edit')
            got = check(OFF, '--packed-source', pack('malformed', edited, text))
            if 'E0382' not in got:
                bad.append(f'malformed ({what}): {got}, expected E0382')
        # A stub of the format before has no such line: the answer is the old one.
        old = re.sub(r'(?m)^ *//iron:clashes .*\n', '', stub)
        old = old.replace('-- iron-stub-borrow: 49\n', '-- iron-stub-borrow: 10\n')
        got = check(OFF, '--packed-source', pack('older', old, text))
        if got != OK:
            bad.append(f'format 10: {got}, expected {OK}')

        def rejects(what, stub_text, body, want=NO):
            text = f'func main() {{\n    {body}\n}}\n'
            packed = pack(re.sub(r'\W', '_', what), stub_text, text)
            for flags in (OFF, ['--borrow-check=on'], ['--borrow-check=strict']):
                got = check(flags, '--packed-source', packed)
                if want not in got:
                    bad.append(f'{what} {flags}: {got}, expected {want}')

        over = build_library(build, os.path.join(work, 'over'), OVER_VENDORED, VENDORED)
        rejects('vendored lent', over, 'lent(turn)')
        rejects('vendored behind', over, 'behind(hb.xs.view())')

        # Every part of a long line is read, and one that is missing is an error.
        long = build_library(build, os.path.join(work, 'wide'), wide(90))
        parts = [l for l in long.split('\n') if re.match(r'//iron:clashes \d+/\d+ ', l)]
        if len(parts) < 2 or max(map(len, long.split('\n'))) > 8192:
            bad.append(f'long line: {len(parts)} parts')
        use = ('var mine: [String] = [all.field_number_0[0]]\n    var w = Wide()\n    '
               'each(w, mine.view(), func() { mine = ["b"] })')
        rejects('long line', long, use)
        for part in parts:
            rejects(f'without {part[:19]}', long.replace(part + '\n', ''), use, 'E0382')
    if bad:
        sys.exit('\n'.join(['FAIL', *bad]))
    print(f'stub_clashes_cases OK ({len(CASES)} programs'
          f'{"" if valgrind else ", valgrind not installed: not run"})')


if __name__ == '__main__':
    main()
