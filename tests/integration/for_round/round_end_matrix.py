#!/usr/bin/env python3
"""Where a `for` round lets go of its element (#2976, with #4241, #2627 and a
part of #2757).

What a round keeps of its element ends after the last read of the variable,
on every way through the round and for every loop that keeps one:

  loop     a list, a list in a field, a view of a list (the keep of the
           round), an array of fixed size and a bounded vector, alone, in a
           field and in an element of a list (the share of the round in the
           copy the loop owns), and a list of interface values (the hold of
           the round), by the element
  element  an object that owns a list, one with a `nocopy` object with and
           without a `drop` block, one with a map, one that holds an
           interface value, an interface value whose implementor is small,
           large, holds a `nocopy` object with and without a `drop` block;
           an object with a number behind a handle and an interface value
           with a number, which are also read through a pointer (POINTER_*)
  change   the element of the round is replaced, or changed where it lies by
           a method, through a function value

One program is built for each of these, without the checker, and run under
valgrind once for each shape of the round, named by the variable CELL:

  GOOD   nothing of the variable can be read after the change. The program
         runs to its end, prints what each element held when the loop
         started, has released what was replaced when the loop is left, and
         changes the elements once more after the loop: no keep is left.
  BAD    the variable is read after the change. The program stops with one of
         the messages of a keep, or reads what the element held or what the
         change left in it: under_read says which, as it was before a keep
         could end early on these routes.

Never a memory error.

  round_end_matrix.py IRONC WORKDIR [-j N] [--stride N] [--only SUBSTRING]
                      [--full] [--no-valgrind] [--table]

Without --full two of the programs of BAD that stop run under valgrind for
each element, and the others without it.
--table prints what every cell did and compares nothing.
"""
import argparse
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

DECLS = '''import os
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var changes = 0
var drops = 0
var hook: func(Int) -> Void = func(i: Int) {}
var ys: [Int] = [7, 8]
nocopy object Token {
    var tag: String
    init(n: Int) { self.tag = name(n) }
    readonly func read() -> String { return self.tag }
}
nocopy object Lease {
    var tag: String
    init(n: Int) { self.tag = name(n) }
    readonly func read() -> String { return self.tag }
    drop { drops += 1 }
}
object Rows {
    var n: Int
    var items: [String]
    init(n: Int) { self.n = n
        self.items = [name(n), name(n)] }
    readonly func text() -> String { return self.items[0] }
    func renew(n: Int) { self.items = [name(n), name(n)] }
}
object Plain {
    var n: Int
    var tok: Token
    init(n: Int) { self.n = n
        self.tok = Token(n) }
    readonly func text() -> String { return self.tok.read() }
    func renew(n: Int) { self.tok = Token(n) }
}
object Ended {
    var n: Int
    var tok: Lease
    init(n: Int) { self.n = n
        self.tok = Lease(n) }
    readonly func text() -> String { return self.tok.read() }
    func renew(n: Int) { self.tok = Lease(n) }
}
object Table {
    var n: Int
    var m: Map[Int, String]
    init(n: Int) { self.n = n
        self.m = Map[Int, String]()
        self.m.put(1, name(n)) }
    readonly func text() -> String { return self.m.get_or(1, "none") }
    func renew(n: Int) { self.m.put(1, name(n)) }
}
interface Shape {
    readonly func size() -> Int
    readonly func text() -> String
    func renew(n: Int)
}
object Small impl Shape {
    var items: [String]
    init(n: Int) { self.items = [name(n)] }
    readonly func size() -> Int { return 2 }
    readonly func text() -> String { return self.items[0] }
    func renew(n: Int) { self.items = [name(n)] }
}
object Wide impl Shape {
    var items: [String]
    var tok: Token
    var pad: [Int; 14]
    init(n: Int) { self.items = [name(n)]
        self.tok = Token(n)
        self.pad = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0] }
    readonly func size() -> Int { return 2 }
    readonly func text() -> String { return self.tok.read() }
    func renew(n: Int) { self.tok = Token(n) }
}
object Lent impl Shape {
    var tok: Lease
    init(n: Int) { self.tok = Lease(n) }
    readonly func size() -> Int { return 2 }
    readonly func text() -> String { return self.tok.read() }
    func renew(n: Int) { self.tok = Lease(n) }
}
object Cell {
    var a: Int
    init(n: Int) { self.a = n }
}
object Number {
    var n: Int
    var h: shared Cell
    var items: [String]
    init(n: Int) { self.n = n
        self.h = shared Cell(n)
        self.items = [name(n)] }
    readonly func text() -> String { return name(self.h.a) }
    func renew(n: Int) { self.h = shared Cell(n)
        self.items = [name(n)] }
}
object Count impl Shape {
    var a: Int
    init(n: Int) { self.a = n }
    readonly func size() -> Int { return 2 }
    readonly func text() -> String { return name(self.a) }
    func renew(n: Int) { self.a = n }
}
object Pointed {
    var p: *unchecked Int
    init(p: *unchecked Int) { self.p = p }
}
func given(var n: Int) -> *unchecked Int { return Ptr.of(n) }
object Holder {
    var n: Int
    var shape: Shape
    init(n: Int) { self.n = n
        self.shape = Wide(n) }
    readonly func text() -> String { return self.shape.text() }
    func renew(n: Int) { self.shape.renew(n) }
}
'''
# element: type, constructor, a number of the variable, whether a `drop` block runs
ELEMS = {
    'rows': ('Rows', 'Rows', 'x.n', False),
    'plain': ('Plain', 'Plain', 'x.n', False),
    'ended': ('Ended', 'Ended', 'x.n', True),
    'table': ('Table', 'Table', 'x.n', False),
    'holder': ('Holder', 'Holder', 'x.n', False),
    'small': ('Shape', 'Small', 'x.size()', False),
    'wide': ('Shape', 'Wide', 'x.size()', False),
    'lent': ('Shape', 'Lent', 'x.size()', True),
    'number': ('Number', 'Number', 'x.n', False),
    'count': ('Shape', 'Count', 'x.size()', False),
}
# loop: type of the list, where it is, what the loop is over
LOOPS = {
    'list': ('[{t}]', 'xs', 'xs'),
    'view': ('[{t}]', 'xs', 'xs.view()'),
    'field': ('[{t}]', 'box.xs', 'box.xs'),
    'viewfixed': ('[{t}; 3]', 'xs', 'xs.view()'),
    'fixed': ('[{t}; 3]', 'xs', 'xs'),
    'bounded': ('[{t}; <= 4]', 'xs', 'xs'),
    'fixedfield': ('[{t}; 3]', 'box.xs', 'box.xs'),
    'inlist': ('[{t}; 3]', 'boxes[0].xs', 'boxes[0].xs'),
}
CHANGES = ('whole', 'method')

# The body of the round: SHOW reads the variable, HOOK changes the element of
# the round, NUM is a number read out of the variable. With each the rounds
# that read, in order.
GOOD = {
    'after': ('SHOW\nHOOK', '012'),
    'never': ('HOOK', ''),
    'break': ('SHOW\nif i == 1 {\n    HOOK\n    break\n}\nSHOW', '001'),
    'continue': ('SHOW\nif i == 0 {\n    HOOK\n    i += 1\n    continue\n}\nSHOW\nHOOK', '01122'),
    'defer': ('val k = i\ndefer hook(k)\nSHOW', '012'),
    'defer_twice': ('val k = i\ndefer { hook(k)\n    ys[0] = 7 }\ndefer { SHOW }\nys[0] = 7', '012'),
    'defer_return': ('val k = i\ndefer hook(k)\nSHOW\nreturn 1', '0'),
    'defer_break': ('val k = i\ndefer hook(k)\nSHOW\nif i == 1 { break }', '01'),
    'return': ('if i == 1 {\n    HOOK\n    return 1\n}\nSHOW', '0'),
    'text': ('val t = x.text()\nHOOK\nprintln("r {t}")', '012'),
    'inner_return': ('for y in ys {\n    HOOK\n    return y\n}\nSHOW', ''),
    'inner_if_return': ('for y in ys {\n    if y == 8 {\n        HOOK\n        return y\n    }\n    SHOW\n}\nSHOW', '0'),
    'inner_break': ('for y in ys {\n    if y == 8 {\n        HOOK\n        break\n    }\n    SHOW\n}', '012'),
    'inner_else': ('for y in ys {\n    if y == 7 { SHOW } else {\n        HOOK\n        break\n    }\n}\nys[0] = 7', '012'),
    'inner_reads': ('for y in ys { SHOW }\nHOOK', '001122'),
    'inner_loop': ('SHOW\nfor y in ys { HOOK }', '012'),
    'inner_nest': ('for y in ys {\n    for z in ys {\n        HOOK\n        return z\n    }\n    SHOW\n}', ''),
    'inner_twice': ('for y in ys {\n    for z in ys {\n        if z == 8 {\n            HOOK\n            return y\n        }\n        SHOW\n    }\n}', '0'),
    'range': ('for k in range(NUM) { HOOK }', ''),
    'while': ('SHOW\nvar k = 0\nwhile k < 2 {\n    HOOK\n    k += 1\n}', '012'),
    'while_true': ('var k = 0\nwhile true {\n    SHOW\n    if k == 1 {\n        HOOK\n        break\n    }\n    k += 1\n}', '001122'),
    'while_cond': ('var k = 0\nwhile k < NUM {\n    if k == 1 {\n        HOOK\n        return k\n    }\n    k += 1\n}', None),
    'if_else': ('if i == 0 {\n    SHOW\n    HOOK\n} else { HOOK }', '0'),
    'if_cond': ('if NUM > 0 { HOOK }', ''),
    'if_past': ('if i == 5 { SHOW }\nHOOK', ''),
    'match': ('match i {\n    0 -> {\n        SHOW\n        HOOK\n    }\n    else -> { HOOK }\n}', '0'),
}
BAD = {
    'before': 'HOOK\nSHOW',
    'between': 'SHOW\nHOOK\nSHOW',
    'next_turn': 'for y in ys {\n    SHOW\n    HOOK\n}',
    'next_turn_if': 'for y in ys {\n    if y == 8 { SHOW }\n    HOOK\n}',
    'after_break': 'for y in ys {\n    HOOK\n    break\n}\nSHOW',
    'after_inner': 'for y in ys { HOOK }\nSHOW',
    'inner_continue': 'for y in ys {\n    if y == 8 {\n        SHOW\n        continue\n    }\n    HOOK\n}',
    'nest_outer_turn': 'for y in ys {\n    if y == 8 { SHOW }\n    for z in ys {\n        HOOK\n        break\n    }\n}',
    'while_next': 'var k = 0\nwhile k < 2 {\n    if k == 1 { SHOW }\n    HOOK\n    k += 1\n}',
    'defer_reads': 'defer { SHOW }\nHOOK',
    'defer_order': 'defer { SHOW }\nval k = i\ndefer hook(k)\nys[0] = 7',
    'if_then': 'if i == 0 { HOOK }\nSHOW',
    'return_reads': 'HOOK\nreturn x.text().len()',
}
# A pointer to a number of the variable is a read of the element for as long
# as it is used, and the number itself is not. AT is the number, SHOWP prints
# what `p` points to.
POINTER_AT = {'number': 'x.h.a', 'count': 'x.a'}
POINTER_GOOD = {
    'number_read': ('val p = AT\nHOOK\nSHOWP', '012'),
    'number_given': ('val p: *unchecked Int = Ptr.of(AT)\nSHOWP\nHOOK', '012'),
    'number_checked': ('val p: *Int = AT\nSHOWP\nHOOK', '012'),
}
POINTER_BAD = {
    'number_of': 'val p: *unchecked Int = Ptr.of(AT)\nHOOK\nSHOWP',
    'number_to': 'val p: *Int = AT\nHOOK\nSHOWP',
    'number_field': 'val q = Pointed(Ptr.of(AT))\nHOOK\nval p = q.p\nSHOWP',
    'number_var': 'val p = given(AT)\nHOOK\nSHOWP',
    'number_turn': 'val p: *unchecked Int = Ptr.of(AT)\nfor y in ys {\n    if y == 8 { SHOWP }\n    HOOK\n}',
}


def shapes_of(elem):
    """{cell: (body, the rounds that read or None)}, {cell: body}"""
    good, bad = dict(GOOD), dict(BAD)
    if elem in POINTER_AT:
        def body(b):
            b = b.replace('AT', POINTER_AT[elem]).replace(
                'SHOWP', 'println("r name number {p} long enough for the heap")')
            return b if elem != 'count' else 'if x is Count {\n' + indent(b, 4) + '}'
        good.update({k: (body(b), want) for k, (b, want) in POINTER_GOOD.items()})
        # (A part of the interface value itself is read-only: no `var` argument.)
        bad.update({k: body(b) for k, b in POINTER_BAD.items() if (elem, k) != ('count', 'number_var')})
    return good, bad


def under_read(loop, elem, change):
    """What a program of BAD does: it stops, or reads on what the element
    held (`old`) or what the change left in it (`new`)."""
    over_list = ELEMS[elem][0] == 'Shape' and loop in ('list', 'field')
    if elem in ('rows', 'table', 'ended', 'number'):
        return 'stops'
    if elem == 'plain':
        return 'old'
    if change == 'whole':
        # (The round of a loop over a view parks no value with a `drop` block.)
        return 'stops' if elem == 'lent' and loop == 'viewfixed' else 'old'
    if elem == 'count':
        return 'new' if over_list else 'old'
    return 'new' if over_list and elem != 'lent' else 'stops'


def indent(text, by):
    return ''.join(' ' * by + line + '\n' for line in text.split('\n'))


def program(loop, elem, change):
    ty, ctor, num, _ = ELEMS[elem]
    lt, place, over = LOOPS[loop]
    lt = lt.format(t=ty)
    three = ', '.join(f'{ctor}({n})' for n in (1, 2, 3))
    out = [DECLS]
    if place == 'xs':
        out.append(f'var xs: {lt} = [{three}]\n')
    else:
        out.append(f'object Box_ {{\n    var xs: {lt}\n    init() {{ self.xs = [{three}] }}\n}}\n')
        out.append('var box = Box_()\n' if loop != 'inlist' else 'var boxes: [Box_] = [Box_()]\n')
    act = f'{place}[i] = {ctor}(i + 11)' if change == 'whole' else f'{place}[i].renew(i + 11)'
    out.append(f'func own(i: Int) {{\n    changes += 1\n    {act}\n}}\n')
    good, bad = shapes_of(elem)
    shapes = {**{k: v[0] for k, v in good.items()}, **bad}
    for cell, body in shapes.items():
        body = body.replace('SHOW', 'println("r {x.text()}")').replace('HOOK', 'hook(i)').replace('NUM', num)
        tail = '' if body.endswith(('return 1', '.len()')) else indent('i += 1', 8)
        out.append(f'func {cell}_() -> Int {{\n    var i = 0\n    for x in {over} {{\n{indent(body, 8)}{tail}    }}\n'
                   '    return 0\n}\n')
    out.append(f'func reset() {{ {place} = [{three}] }}\n')
    out.append('func main() {\n    hook = own\n    for cell in OS.env_or("CELL", "").split(",") {\n'
               '        reset()\n        changes = 0\n        drops = 0\n        ys[0] = 7\n'
               '        println("cell {cell}")\n        var got = 0\n')
    for cell in shapes:
        out.append(f'        if cell == "{cell}" {{ got = {cell}_() }}\n')
    out.append('        println("left {changes} {drops}")\n        for i in range(3) { own(i) }\n'
               f'        println("end {{{place}[0].text().len() + {place}[2].text().len()}}")\n    }}\n}}\n')
    return ''.join(out)


STOP_TEXTS = ('list changed while a pointer to one of its elements is in use',
              'an element that a for loop is reading was released',
              'a part of a value that is in use was released',
              'an object that is in use was changed',
              'stale pointer',
              'is in use', 'changed while', 'changed under')


def text(n):
    return f'r name number {n} long enough for the heap'


def verdict(loop, elem, change, cell, code, out, err):
    """(what the cell did, what is wrong with it or None); `out` is what it
    printed, `code` the exit status where it did not reach its end."""
    lines = out.strip().split('\n') if out.strip() else []
    reads = [line for line in lines if line.startswith('r ')]
    ended = bool(lines) and lines[-1].startswith('end ')
    if not ended and not (code not in (0, 99) and any(t in err for t in STOP_TEXTS)):
        return 'bad', f'exit {code}: {(out + err)[-600:]}'
    did = 'stops' if not ended else 'new' if any(int(r.split()[3]) > 3 for r in reads) else 'old'
    if ended:
        m = re.search(r'^left (\d+) (\d+)$', out, re.M)
        if not m or (int(m[2]) != int(m[1]) if ELEMS[elem][3] else m[2] != '0'):
            return did, f'what was replaced is not released once when the loop is left: {m and m[0]}'
    good = shapes_of(elem)[0]
    if cell in good:
        if not ended:
            return did, 'a correct program is stopped: ' + err[-300:]
        want = good[cell][1]
        if want is not None and reads != [text(int(c) + 1) for c in want]:
            return did, f'reads {reads}'
        return did, None
    if cell == 'return_reads' and ended:
        did = under_read(loop, elem, change) if under_read(loop, elem, change) != 'stops' else did
    if did != under_read(loop, elem, change):
        return did, f'the variable is read after the change: {did}, not {under_read(loop, elem, change)}; {reads}'
    return did, None


def run(cmd, limit, env=None):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=limit, env=env, errors='replace')


def main():
    args = sys.argv[1:]
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    ap = argparse.ArgumentParser(add_help=False)
    for flag in ('--no-valgrind', '--table', '--full'):
        ap.add_argument(flag, action='store_true')
    ap.add_argument('-j', default='4')
    ap.add_argument('--only', default='')
    ap.add_argument('--stride', default='1')
    opt = vars(ap.parse_args(args[2:]))
    os.makedirs(work, exist_ok=True)
    valgrind = not opt['no_valgrind'] and \
        subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode == 0
    # (A list of interface values has no view.)
    programs = [(lo, e, c) for lo in LOOPS for e in ELEMS for c in CHANGES
                if not (lo == 'view' and ELEMS[e][0] == 'Shape')]
    programs = [p for p in programs if opt['only'] in '-'.join(p)][::int(opt['stride'])]
    jobs = int(opt['j'])

    def build(p):
        src = os.path.join(work, '-'.join(p) + '.iron')
        exe = src[:-5] + '.bin'
        with open(src, 'w') as f:
            f.write(program(*p))
        r = run([ironc, 'build', '--borrow-check=off', src, '-o', exe], 300)
        return p, exe, None if r.returncode == 0 else (r.stdout + r.stderr)[:800]

    def cells_of(job):
        """Runs the cells in one process, and each alone once one stops."""
        p, exe, cells, checked = job
        cmd = ['sh', '-c', 'ulimit -c 0; exec "$@"', 'sh']
        if valgrind and checked:
            cmd += ['valgrind', '-q', '--error-exitcode=99', '--leak-check=no']
        r = run(cmd + [exe], 240, dict(os.environ, CELL=','.join(cells)))
        if re.search(r'Invalid (read|write|free)|uninitialised', r.stderr):
            return p, [(c, ('memory', 'memory error among these: ' + r.stderr[:1500])) for c in cells]
        parts = re.split(r'^cell (\w+)\n', r.stdout, flags=re.M)
        if len(cells) > 1 and (r.returncode != 0 or parts[1::2] != cells):
            return p, [v for c in cells for v in cells_of((p, exe, [c], checked))[1]]
        return p, [(c, verdict(*p, c, r.returncode, parts[2 * i + 2] if len(parts) > 2 * i + 2 else '', r.stderr))
                   for i, c in enumerate(cells)]

    bad, count, table = 0, {}, {}
    with ThreadPoolExecutor(jobs) as ex:
        built = list(ex.map(build, programs))
        for p, _, why in built:
            if why:
                bad += 1
                print(f'FAIL {"-".join(p)} does not build: {why}')
        todo = []
        for p, exe, why in built:
            if why:
                continue
            good_cells, bad_cells = (list(s) for s in shapes_of(p[1]))
            todo.append((p, exe, good_cells, True))
            if opt['table'] or under_read(*p) != 'stops':
                todo.append((p, exe, bad_cells, True))
            else:
                # One process each: two of them under valgrind, others for
                # the next program.
                at = programs.index(p) * 2
                few = {(at + k) % len(bad_cells) for k in range(2)}
                todo += [(p, exe, [cell], opt['full'] or k in few) for k, cell in enumerate(bad_cells)]
        for p, cells in ex.map(cells_of, todo):
            good = shapes_of(p[1])[0]
            for cell, (did, why) in cells:
                key = 'correct, runs' if cell in good and did in ('old', 'new') else \
                      ('correct, ' if cell in good else 'read after the change, ') + did
                count[key] = count.get(key, 0) + 1
                table.setdefault(p, {})[cell] = did
                if why and not opt['table']:
                    bad += 1
                    print(f'FAIL {"-".join(p)} {cell}: {why}')
    if opt['table']:
        for p, cells in table.items():
            print('-'.join(p), '| correct:', ' '.join(sorted({cells[c] for c in GOOD})),
                  '| read after:', ' '.join(sorted({cells[c] for c in BAD})),
                  *(f'{c}:{cells[c]}' for c in (*POINTER_GOOD, *POINTER_BAD) if c in cells))
    for p, exe, _ in built:
        if os.path.exists(exe):
            os.remove(exe)
    print(f'{len(table)} programs, {sum(count.values())} runs: ' +
          ', '.join(f'{v} {k}' for k, v in sorted(count.items())))
    if bad or not table:
        print(f'for_round_end_matrix FAILED ({bad})')
        return 1
    print('for_round_end_matrix OK' + ('' if valgrind else ' (without valgrind)'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
