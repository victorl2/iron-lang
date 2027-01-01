#!/usr/bin/env python3
"""A method called on a part of a captured `self` (#1896).

A small method is inlined into the closure, task or parallel `for` that calls
it, and its receiver becomes a slot named `self` there. Captures were found by
name, so that slot was taken for the captured `self`: the C assigned the part
to the whole object. It did not compile where the types differ, and where they
are the same (an element of `kids` below) `self` was overwritten in silence.

  body     arg, bound, nested, stage, spawn, pfor: what captures `self`
  method   the method `self` belongs to: change (may change its object),
           readonly, init, generic (of an object with a type parameter),
           default (a default method of an interface, which reaches the
           parts through methods)
  part     what the method inside the body is called on (PARTS below)
  callee   readonly for every part, and for the parts of CHANGED also one
           that changes the part (not in a readonly method, nor in a parallel
           `for`, where that is a race)

Every program reads all of `self` after the calls, inside the body and after
it, and must print what this script computes: with the default options,
without the checker, with --no-optimize and with --debug.

One more program is the one of the issue.

Usage: field_calls.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--expect-broken]
--expect-broken: for a compiler without the fix; passes when a program fails.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

BODIES = ('arg', 'bound', 'nested', 'stage', 'spawn', 'pfor')
METHODS = ('change', 'readonly', 'init', 'generic', 'default')
MODES = ((), ('--borrow-check=off',), ('--no-optimize',), ('--debug',))

PRELUDE = '''interface Shape { readonly func area() -> Int }
object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    readonly func peek() -> Int { return self.v }
    readonly func plus(n: Int) -> Int { return self.v + n }
    func bump() -> Int {
        self.v = self.v + 1
        return self.v
    }
}
object Square impl Shape {
    val side: Int
    readonly func area() -> Int { return self.side * self.side }
}
object Named {
    val text: String
    readonly func size() -> Int { return self.text.len() }
}
object Pair[T] {
    val a: T
    val b: T
    readonly func second() -> T { return self.b }
}
object Wrap {
    var inner: Cell
    init(c: Cell) { self.inner = c }
    readonly func through() -> Int { return self.inner.peek() }
}
object Kid {
    val id: Int
    val kids: [Kid]
    readonly func name() -> Int { return self.id }
    func total() -> Int {
        var sum = 0
        run(func() { sum = self.kids[0].name() * 100 + self.kids[1].name() * 10 + self.id })
        return sum
    }
}
func run(f: func() -> Void) { f() }
func same(got: String, want: String) {
    assert(got == want, "printed {got}, wanted {want}")
}
'''

# part: (expression, value)
PARTS = {
    'field': ('self.cell.peek()', 3),
    'argument': ('self.cell.plus(4)', 7),
    'deep': ('self.wrap.inner.peek()', 5),
    'through': ('self.wrap.through()', 5),
    'element': ('self.cells[1].peek()', 8),
    'string': ('self.named.size()', 7),
    'generic': ('self.pair.second()', 12),
    'interface': ('self.shape.area()', 49),
    'handle': ('self.far.area()', 16),
    'own': ('self.seen()', 3),
}
CHANGED = {
    'field': ('self.cell.bump()', 4),
    'deep': ('self.wrap.inner.bump()', 6),
    'element': ('self.cells[1].bump()', 9),
}
FIELDS = '''    var cell: Cell
    var wrap: Wrap
    var cells: [Cell]
    val named: Named
    val pair: Pair[Int]
    val shape: Shape
    val far: shared Square
'''
VALUES = {
    'cell': 'Cell(3)', 'wrap': 'Wrap(Cell(5))', 'cells': '[Cell(7), Cell(8)]',
    'named': 'Named("six {100}")', 'pair': 'Pair(11, 12)', 'shape': 'Square(7)',
    'far': 'shared Square(4)',
}
ALL = ('{self.cell.v} {self.wrap.inner.v} {self.cells[0].v} {self.cells[1].v} {self.named.text} '
       '{self.pair.a} {self.pair.b} {self.far.side}')
SEEN = '    readonly func seen() -> Int { return self.cell.v }\n'


def wrap(body, inner, expected):
    """The statements of a body that writes the text of `inner` into `s`, and
    leaves it in `out`. A parallel `for` has no result: it compares."""
    text = '|'.join(expected)
    lines = ['    ' + line for line in ['var s = ""'] + inner]
    give = lines + ['    out = s']
    start = ['var out = ""']
    if body == 'arg':
        return start + ['run(func() {'] + give + ['})']
    if body == 'bound':
        return start + ['val f = func() {'] + give + ['}', 'f()']
    if body == 'nested':
        return start + ['run(func() {', '    run(func() {'] + ['    ' + l for l in give] + ['    })', '})']
    if body == 'stage':
        return start + ['val one = [1]', 'one.forEach(func(e: Int) {'] + give + ['})']
    if body == 'spawn':
        return ['val t = spawn("t") {'] + lines + ['    return s', '}', 'var out = await t']
    return ['for i in range(1) parallel {'] + lines + [f'    same(s, "{text}|")', '}', f'var out = "{text}|"']


def indent(lines, by):
    return ''.join(' ' * by + line + '\n' for line in lines)


def say(text):
    return f's = "{{s}}{text}|"'


def default_program(body):
    """The default method sees no field: it calls what the interface declares."""
    inner = ['val a = self.cell().peek()', 'val b = self.own()', say('{a} {b} {self.cell().v}')]
    work = wrap(body, inner, ['3 9 3']) + ['return "{out}{self.cell().v} {self.own()}"']
    code = (PRELUDE + 'interface Desk {\n    readonly func cell() -> Cell\n    readonly func own() -> Int\n'
            '    readonly func work() -> String {\n' + indent(work, 8) + '    }\n}\n'
            'object Table impl Desk {\n    val c: Cell\n    val n: Int\n'
            '    readonly func cell() -> Cell { return self.c.copy() }\n'
            '    readonly func own() -> Int { return self.n }\n}\n'
            'func main() {\n    val t = Table(Cell(3), 9)\n    println(t.work())\n    println("{t.c.v} {t.n}")\n}\n')
    return code, ['3 9 3|3 9', '3 9']


def program(body, method):
    if method == 'default':
        return default_program(body)
    # A closure bound to a name may not capture an object that owns a list or
    # holds an interface value (E0328): there `cells` is a Cell, `shape` a Square.
    bound = body == 'bound'

    def one(text):
        return text.replace('self.cells[0].v', 'self.cells.v').replace('self.cells[1]', 'self.cells') if bound else text

    state = {'field': 3, 'deep': 5, 'element': 8}
    inner, said = [], []
    for name, (call, value) in PARTS.items():
        inner += [f'val {name}_1 = {one(call)}', say(f'{name} {{{name}_1}}')]
        said.append(f'{name} {value}')
    if method != 'readonly' and body != 'pfor':
        for name, (call, value) in CHANGED.items():
            inner += [f'val {name}_2 = {one(call)}', say(f'{name} {{{name}_2}}')]
            said.append(f'{name} {value}')
            state[name] = value
    whole = f"{state['field']} {state['deep']} {state['element'] if bound else 7} {state['element']} six 100 11 12 4"
    inner.append(say(one(ALL)))
    said.append(whole)
    work = wrap(body, inner, said) + [f'out = "{{out}}{one(ALL)}"']
    sets = [f'self.{f} = {v}' for f, v in {**VALUES, **({'cells': 'Cell(8)'} if bound else {})}.items()]
    generic = method == 'generic'
    if generic:
        sets.append('self.extra = extra')
    if method == 'init':
        sets += work + ['println(out)']
    code = PRELUDE + f"object Desk{'[T]' if generic else ''} {{\n"
    code += FIELDS.replace('[Cell]', 'Cell').replace('Shape', 'Square') if bound else FIELDS
    code += '    val extra: T\n' if generic else ''
    code += f"    init({'extra: T' if generic else ''}) {{\n" + indent(sets, 8) + '    }\n' + SEEN
    if method != 'init':
        code += ('    readonly' if method == 'readonly' else '   ') + ' func work() -> String {\n'
        code += indent(work + ['return out'], 8) + '    }\n'
    code += f"}}\nfunc main() {{\n    var d = Desk({'true' if generic else ''})\n"
    if method != 'init':
        code += '    println(d.work())\n'
    code += f"    println(\"{one(ALL).replace('self.', 'd.')}\")\n"
    # A receiver of the type of `self`: the wrong store compiled.
    code += '    var top = Kid(1, [Kid(2, []), Kid(3, [])])\n    println("{top.total()} {top.id} {top.kids.len()}")\n}\n'
    return code, ['|'.join(said) + '|' + whole, whole, '231 1 2']


# The program of the issue: the method reads the part too while the task runs.
ISSUE = PRELUDE + '''object Desk {
    var cell: Cell
    init() { self.cell = Cell(3) }
    func both_read() -> Int {
        val t = spawn("t") { return self.cell.peek() }
        val mine = self.cell.peek()
        return mine * 10 + await t
    }
}
func main() {
    var d = Desk()
    println("{d.both_read()} {d.cell.v}")
}
'''


def check(ironc, root, name, code, expected):
    failed = []
    for n, mode in enumerate(MODES):
        label = f"{name} [{' '.join(mode) or 'default'}]"
        work = os.path.join(root, f'{name}_{n}')
        os.makedirs(work, exist_ok=True)
        with open(os.path.join(work, 'p.iron'), 'w') as f:
            f.write(code)
        built = subprocess.run([ironc, 'build', *mode, 'p.iron', '-o', 'p'], cwd=work,
                               capture_output=True, text=True, timeout=300)
        if built.returncode:
            lines = [l for l in (built.stdout + built.stderr).splitlines() if 'error' in l]
            failed.append(f'{label}: does not build: {lines[:1]}')
            continue
        ran = subprocess.run([os.path.join(work, 'p')], capture_output=True, text=True, timeout=60)
        if ran.returncode or ran.stdout != '\n'.join(expected) + '\n':
            got, want = (t.replace('\n', '|').split('|') for t in (ran.stdout, '\n'.join(expected) + '\n'))
            at = next((i for i, (g, w) in enumerate(zip(got, want)) if g != w), min(len(got), len(want)))
            failed.append(f'{label}: exit {ran.returncode}, printed {got[at:at + 1]}, wanted {want[at:at + 1]}; '
                          f'{ran.stderr.strip()[:200]}')
    return failed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--expect-broken', action='store_true')
    args = ap.parse_args()
    cells = {f'{b}_{m}': program(b, m) for b in BODIES for m in METHODS}
    cells['issue'] = (ISSUE, ['33 3'])
    cells = {n: c for n, c in cells.items() if args.only in n}
    root = os.path.abspath(args.keep or tempfile.mkdtemp(prefix='self_field_calls_'))
    ironc = os.path.abspath(args.ironc)
    failed, broken = [], 0
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for r in pool.map(lambda c: check(ironc, root, c[0], *c[1]), cells.items()):
                failed += r
                broken += bool(r)
    finally:
        if not args.keep:
            shutil.rmtree(root, ignore_errors=True)
    for f in failed:
        print(f)
    print(f'{len(cells)} programs in {len(MODES)} modes, {broken} programs with a failure')
    ok = cells and (broken if args.expect_broken else not broken)
    print('self_field_calls ' + ('OK' if ok else 'FAILED'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
