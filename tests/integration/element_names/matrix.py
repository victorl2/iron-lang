#!/usr/bin/env python3
"""Two element types with one C type do not share a holder's type (#4151).

`shared N` and `weak N` are both `Iron_N *` in C, a `Mutex[Int]` and a
`Mutex[String]` are both `Iron_Mutex *`, and `object N_` was spelled as
`shared N` is inside a name. An array, an optional, a box, a lock or a table
of the one then used the drop function of the other: freed memory was read,
an object leaked, or the C did not compile.

One program per pair of elements and order: it makes every holder of both
elements, gives each a second value (a copy first, where the holder can be
copied), makes an object that has it as a field, and lets them end. It must build, print `ok`, and be clean under
valgrind when --valgrind is given.

Usage: matrix.py IRONC [--jobs N] [--only SUBSTRING] [--valgrind] [--debug]
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile

TYPES = '''object N {
    var n: Int
    init(i: Int) { self.n = i }
}
object N_ {
    var s: String
    init(i: Int) { self.s = "text {i}" }
}
object G[T] {
    var v: T
    init(v: T) { self.v = v }
}
enum M[T] { Has(T), Nil }
object Kids {
    var kids: [weak Kids; 2]
    var n: Int
    init(i: Int) {
        self.n = i
        self.kids = [weak null, weak null]
    }
}
object Owner {
    var hs: [shared Kids; 2]
    init() { self.hs = [shared Kids(1), shared Kids(2)] }
}
func full(i: Int) -> Channel[String] {
    val c = Channel[String](2)
    c.send("text {i}")
    return c
}
func fields() {
    var w = Owner()
    w.hs[0].kids[1] = w.hs[1].weak()
}
'''

# name: the type, a new value ({i} is a number), what it is: a handle or
# object that can be copied ('copy'), or a lock or channel, which cannot.
ELEMENTS = {
    'shared': ('shared N', 'shared N({i})', 'copy'),
    'weak': ('weak N', 'keep.weak()', 'copy'),
    'named': ('N_', 'N_({i})', 'copy'),
    'mutex_int': ('Mutex[Int]', 'Mutex({i})', 'lock'),
    'mutex_text': ('Mutex[String]', 'Mutex("text {i}")', 'lock'),
    'channel_int': ('Channel[Int]', 'Channel[Int](2)', 'lock'),
    'channel_text': ('Channel[String]', 'full({i})', 'lock'),
    'rwlock_int': ('RWLock[Int]', 'RWLock({i})', 'lock'),
    'rwlock_text': ('RWLock[String]', 'RWLock("text {i}")', 'lock'),
    'shared_mutex_int': ('shared Mutex[Int]', 'shared Mutex({i})', 'copy'),
    'shared_mutex_text': ('shared Mutex[String]', 'shared Mutex("text {i}")', 'copy'),
}

PAIRS = [('shared', 'weak'), ('shared', 'named'), ('weak', 'named'),
         ('mutex_int', 'mutex_text'), ('channel_int', 'channel_text'),
         ('rwlock_int', 'rwlock_text'), ('shared_mutex_int', 'shared_mutex_text')]

# name: the type, the value, how it is copied ('=', '.copy()' or None).
# A table has no literal: its value is what is put in it.
HOLDERS = {
    'array': ('[{T}; 2]', '[{A}, {B}]', '='),
    'vector': ('[{T}; <=3]', '[{A}, {B}]', '='),
    'optional': ('{T}?', '{A}', '='),
    'list': ('[{T}]', '[{A}, {B}]', '.copy()'),
    'list_optional': ('[{T}?]', '[{A}, null]', '.copy()'),
    'array_optional': ('[{T}?; 2]', '[{A}, null]', '='),
    'array_array': ('[[{T}; 2]; 2]', '[[{A}, {B}], [{A}, {B}]]', '='),
    'list_array': ('[[{T}; 2]]', '[[{A}, {B}]]', '.copy()'),
    'optional_array': ('[{T}; 2]?', '[{A}, {B}]', '='),
    'tuple': ('({T}, Int)', '({A}, 1)', '='),
    'tuple_array': ('([{T}; 2], Int)', '([{A}, {B}], 1)', '='),
    'object': ('G[{T}]', 'G[{T}]({A})', '='),
    'object_array': ('G[[{T}; 2]]', 'G[[{T}; 2]]([{A}, {B}])', '='),
    'enum': ('M[{T}]', 'M.Has({A})', '='),
    'enum_array': ('M[[{T}; 2]]', 'M.Has([{A}, {B}])', '='),
    'box': ('Box[{T}]', 'Box({A})', None),
    'box_array': ('Box[[{T}; 2]]', 'Box([{A}, {B}])', None),
    'mutex': ('Mutex[{T}]', 'Mutex[{T}]({A})', None),
    'mutex_array': ('Mutex[[{T}; 2]]', 'Mutex[[{T}; 2]]([{A}, {B}])', None),
    'shared_array': ('shared [{T}; 2]', 'shared [{A}, {B}]', '='),
    'shared_list': ('shared [{T}]', 'shared [{A}, {B}]', '='),
    'map': ('Map[Int, {T}]', ('{A}',), '.copy()'),
    'map_array': ('Map[Int, [{T}; 2]]', ('[{A}, {B}]',), '.copy()'),
    'map_optional': ('Map[Int, {T}?]', ('{A}',), '.copy()'),
}


def refused(holder, element):
    """The language has no such holder."""
    if element == 'weak':       # E0297: a weak handle cannot be optional
        return holder in ('optional', 'list_optional', 'array_optional', 'map_optional')
    if ELEMENTS[element][2] == 'lock':  # E0286: a nocopy value stored in a field
        return holder in ('object', 'object_array')
    return False


def use(holder, element, k):
    """What the program declares and does with one holder of one element."""
    type_, value, kind = ELEMENTS[element]
    holder_type, made, copied = HOLDERS[holder]

    def fill(text, n):
        return (text.replace('{T}', type_).replace('{A}', value.replace('{i}', str(n)))
                .replace('{B}', value.replace('{i}', str(n + 1))))
    out = ''
    for i, name in enumerate(('a', 'b')):
        if isinstance(made, tuple):
            out += f'    var {name}{k} = {fill(holder_type, 0)}()\n'
            for n in (0, 1):    # the second put replaces the first
                out += f'    {name}{k}.put(1, {fill(made[0], k + 2 * i + n)})\n'
        else:
            out += f'    var {name}{k}: {fill(holder_type, 0)} = {fill(made, k + 2 * i)}\n'
    if copied and kind == 'copy':
        by = '' if copied == '=' else copied
        out += f'    var c{k} = a{k}{by}\n    c{k} = b{k}{by}\n'
    # The holder as the field of an object.
    first = f'{fill(holder_type, 0)}()' if isinstance(made, tuple) else fill(made, k + 6)
    field = (f'object F{k} {{\n    var v: {fill(holder_type, 0)}\n'
             f'    init(keep: shared N) {{ self.v = {first} }}\n}}\n')
    return field, out + f'    var f{k} = F{k}(keep)\n'


def program(pair):
    functions, calls, uses, k = '', '', 0, 0
    for holder in HOLDERS:
        if any(refused(holder, e) for e in pair):
            continue
        body = ''
        for element in pair:
            k += 10
            field, text = use(holder, element, k)
            functions += field
            body += text
            uses += 1
        functions += f'func in_{holder}(keep: shared N) {{\n{body}}}\n'
        calls += f'    in_{holder}(keep)\n'
    if set(pair) == {'shared', 'weak'}:
        calls += '    fields()\n'
    return uses, (TYPES + functions + 'func main() {\n    val keep = shared N(7)\n' +
                  calls + '    println("ok {keep.n}")\n}\n')


def run(args, work, pair):
    uses, source = program(pair)
    path = os.path.join(work, '-'.join(pair))
    with open(path + '.iron', 'w') as f:
        f.write(source)
    r = subprocess.run([args.ironc, 'build', '--borrow-check=off', *(['--debug'] if args.debug else []),
                        path + '.iron', '-o', path + '.bin'], cwd=work, capture_output=True, text=True)
    if r.returncode:
        return uses, 'does not build:\n' + (r.stdout + r.stderr)[:1500]
    tool = ['valgrind', '-q', '--leak-check=full', '--show-leak-kinds=definite,indirect',
            '--errors-for-leak-kinds=definite,indirect', '--error-exitcode=9'] if args.valgrind else []
    r = subprocess.run(tool + [path + '.bin'], capture_output=True, text=True)
    if r.returncode or r.stdout != 'ok 7\n' or (args.valgrind and r.stderr):
        return uses, f'exit {r.returncode}, printed {r.stdout!r}:\n' + r.stderr[:1500]
    return uses, None


def main():
    p = argparse.ArgumentParser()
    p.add_argument('ironc')
    p.add_argument('--jobs', type=int, default=int(os.environ.get('IRON_TEST_JOBS', '4')))
    p.add_argument('--only', default='')
    p.add_argument('--valgrind', action='store_true')
    p.add_argument('--debug', action='store_true')
    args = p.parse_args()
    args.ironc = os.path.abspath(args.ironc)
    pairs = [q for pair in PAIRS for q in (pair, pair[::-1]) if args.only in '-'.join(q)]
    failed = total = 0
    with tempfile.TemporaryDirectory() as work, \
            concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for pair, (uses, why) in zip(pairs, pool.map(lambda q: run(args, work, q), pairs)):
            total += uses
            if why:
                failed += 1
                print(f'FAIL {pair[0]} then {pair[1]}: {why}')
    print(f'{len(pairs)} programs, {total} holders, {failed} programs failed')
    return 1 if failed or not pairs else 0


if __name__ == '__main__':
    sys.exit(main())
