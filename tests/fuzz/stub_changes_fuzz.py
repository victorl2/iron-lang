#!/usr/bin/env python3
"""What a library function changes, through its stub and through its source (#1635).

For each seed: a library of generated functions and methods that change
what they are given in generated ways (through a `shared` handle, a `var`
parameter, the receiver, a global of the library, a function they run, a
`drop` block, each other), and a consumer whose functions each hold one
place as an operand while a later operand calls into the library. The
consumer is checked twice: against the `.iron-stub` the library's build
wrote, and with the library's source in the same file. The reference is
the source build, where the checker reads the bodies. Every function of
the consumer must get the same verdict from both.

The generator leaves out what the stub is known to state as "anything"
(docs/dev/BORROW-CHECK.md, operands in use): an instance of a generic
type on a changed path, and a method that the library calls through an
interface and that changes its receiver.

With `--far` the library also has what runs in the consumer or out of
its sight: a generic type with the methods of the library's interface and
a `drop` block (its methods are made in the consumer), an interface with
a default method (copied into the consumer's instance of its implementor), a private type
with a `drop` block handed out behind the interface, and functions that
call the interface. The consumer's functions call these too. These come
from a random stream of their own, so the programs without `--far` are
the ones they were.

With `--loops` (#1723) the library has functions and methods that take a
function and call it, hand it on, keep it, do both, or leave it alone,
and the consumer's functions call them in a `for` loop over a list of the
program, giving a lambda or a named function that changes that list or
does not. The loop rule must take the function to run during the call
exactly when the library function may call it, which the stub states
(`calls(f)`) and the source shows. Besides the two builds agreeing, each
verdict is the one the generator worked out. These programs come from a
random stream of their own and replace the consumer's other functions.

With `--globals` the library also has `pub` globals, which its stub
declares (#1612): a list, an object and a counter its functions change,
and a constant list. The consumer has more functions, which hold a place
under one of those globals as an operand, or loop over the list, while
they call into the library. The first kind must get the same verdict from
both builds, like the others. A loop is held to less: the stub says which
globals a function writes and not what it does to each, so the stub build
may reject a loop the source build accepts, and may never accept one the
source build rejects. These too come from a random stream of their own.

Usage: stub_changes_fuzz.py IRON_BIN WORK_DIR FIRST_SEED LAST_SEED [--far] [--globals] | [--loops]
"""
import os
import random
import re
import shutil
import subprocess
import sys

LIT = '"a literal that is long enough for the heap, number {}"'

LIB_HEAD = '''var store: [String] = []
var count = 0

pub object Inner {
    pub var t: String
    pub init(t: String) { self.t = t }
}

pub object Cell {
    pub var s: String
    pub var n: Int
    pub var xs: [String]
    pub var inner: Inner
    pub var o: String?
    pub init(s: String, t: String, u: String) {
        self.s = s
        self.n = 0
        self.xs = [t]
        self.inner = Inner(u)
        self.o = null
    }
%METHODS%
}

pub object Wiper {
    pub val n: Int
    val c: shared Cell
    pub init(n: Int, c: shared Cell) {
        self.n = n
        self.c = c
    }
    drop { %DROP% }
}

pub object Counter {
    pub val n: Int
    drop { count = count + 1 }
}

func size(k: String) -> Int {
    if k == "" { return 0 }
    return 1
}

pub func make_cell(s: String) -> shared Cell {
    return shared Cell(s, "{s} in the list", "{s} inside")
}
'''

APP_HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func width(k: String, n: Int) -> Int { return k.upper().len() + n }
var mine: [String] = []
func clear_mine() -> Int {
    mine.clear()
    return 1
}
func grow_mine() -> Int {
    mine.push(name(9))
    return 1
}
func calm() -> Int { return 1 }
'''


GLOBALS_LIB = '''
pub var shelf: [String] = ["a string on the shelf, long enough for the heap"]
pub var slot: Cell = Cell("the slot, long enough for the heap", "the slot's list item, long enough",
                          "the slot's inner string, long enough")
pub var tally = 0
pub val fixed: [String] = ["a constant string, long enough for the heap"]
'''

FAR_LIB = '''
pub interface Poker { func poke() -> Int }
pub interface Marker {
    func mark(c: shared Cell) -> Int {
        %MARK%
        return 1
    }
}
pub object Gen[T] impl Poker {
    pub val c: shared Cell
    pub var t: T
    pub init(c: shared Cell, t: T) {
        self.c = c
        self.t = t
    }
    func poke() -> Int {
        %POKE%
        return 1
    }
    drop { %GENDROP% }
}
pub object Plain[T] impl Marker {
    pub val n: T
}
-- Runs a function of the consumer. (A type of the consumer cannot
-- implement an interface of the library, #1625.)
pub object Loud impl Poker {
    val f: func() -> Int
    pub init(f: func() -> Int) { self.f = f }
    func poke() -> Int { return self.f() }
}
object Secret impl Poker {
    val c: shared Cell
    func poke() -> Int { return 1 }
    drop { %SECRETDROP% }
}
pub func make_secret(c: shared Cell) -> Poker { return Secret(c) }
pub func poke_it(var p: Poker) -> Int { return p.poke() }
pub func poke_any[P: Poker](var p: P) -> Int { return p.poke() }
pub func mark_any[M: Marker](var m: M, c: shared Cell) -> Int { return m.mark(c) }
var kept: Poker? = null
pub func keep(p: Poker) { kept = p.copy() }
pub func let_go() -> Int {
    kept = null
    return 1
}
'''

FAR_APP = '''
func loud() -> Int {
    %LOUD%
    return 1
}
func end_poker(var p: Poker?) -> Int {
    p = null
    return 1
}
'''


LOOP_LIB = '''
var held: func() -> Int = func() -> Int { return 0 }
pub interface Goer { readonly func go(f: func() -> Int) -> Int }
pub object Straight impl Goer {
    pub val n: Int
    pub readonly func go(f: func() -> Int) -> Int { return f() + self.n }
}
pub object Idle impl Goer {
    pub val n: Int
    pub readonly func go(f: func() -> Int) -> Int { return self.n }
}
pub interface Sitter { readonly func sit(f: func() -> Int) -> Int }
pub object Still impl Sitter {
    pub val n: Int
    pub readonly func sit(f: func() -> Int) -> Int { return self.n }
}
'''


class Gen:
    def __init__(self, seed, far=False, loops=False, with_globals=False):
        self.r = random.Random(seed * 7919 + 1635)
        self.far = far
        self.loops = loops
        self.r3 = random.Random(seed * 15485863 + 1723)
        self.runners = []   # (call text with %F%, may it call the function)
        self.expected = {}  # test index -> rejected
        self.with_globals = with_globals
        self.rg = random.Random(seed * 15485863 + 1612)
        self.gloops = set()  # the consumer's functions that loop over a global
        self.r2 = random.Random(seed * 104729 + 16350)
        self.direct = self.r2.random() < 0.5
        self.lits = 0
        self.funcs = []     # (name, [param kinds])
        self.methods = []   # names; each takes (k: String)

    def lit(self):
        self.lits += 1
        return LIT.format(self.lits)

    # One statement that changes, or only reads, the Cell reached as `c`.
    def cell_effect(self, c):
        r = self.r
        return r.choice([
            lambda: f'{c}.s = {self.lit()}',
            lambda: f'{c}.xs = [{self.lit()}]',
            lambda: f'{c}.xs.push({self.lit()})',
            lambda: f'{c}.xs[0] = {self.lit()}',
            lambda: f'{c}.xs.clear()',
            lambda: f'{c}.n = {c}.n + 1',
            lambda: f'{c}.inner = Inner({self.lit()})',
            lambda: f'{c}.inner.t = {self.lit()}',
            lambda: f'{c}.o = {self.lit()}',
            lambda: f'{c}.o = null',
            lambda: f'count = count + size({c}.s)',
            lambda: f'count = count + {c}.xs.len()',
        ])()

    def list_effect(self, xs):
        return self.r.choice([
            f'{xs}.push({self.lit()})',
            f'{xs}.clear()',
            f'count = count + {xs}.len()',
            f'if {xs}.len() > 0 {{ {xs}[0] = {self.lit()} }}',
        ])

    def body(self, params, callees):
        r = self.r
        out = []
        for _ in range(r.randint(1, 4)):
            kinds = [k for k in params if k != 'k']
            pick = r.choice(kinds + kinds + ['global', 'call', 'block'])
            if pick == 'c':
                out.append(self.cell_effect('c'))
            elif pick == 'v':
                out.append(self.cell_effect('v'))
            elif pick == 'self':
                out.append(self.cell_effect('self'))
            elif pick == 'xs':
                out.append(self.list_effect('xs'))
            elif pick == 'f':
                out.append('count = count + f()')
            elif pick == 'global':
                out.append(r.choice([f'store.push({self.lit()})', 'store.clear()',
                                     'count = count + store.len()']))
            elif pick == 'block' and 'c' in params:
                self.lits += 1
                out.append(r.choice([f'val w{self.lits} = Wiper(1, c)\n    count = count + w{self.lits}.n',
                                     f'val q{self.lits} = Counter(1)\n    count = count + q{self.lits}.n']))
            elif pick == 'call' and callees:
                name, kinds2 = r.choice(callees)
                if all(k in params or k == 'k' for k in kinds2):
                    args = ', '.join({'c': 'c', 'v': 'v', 'xs': 'xs', 'f': 'f',
                                      'k': self.lit()}[k] for k in kinds2)
                    out.append(f'count = count + {name}({args})')
        return out

    # What a function of the library does to the library's pub globals,
    # picked by the stream of the globals.
    def global_stmts(self):
        if not self.with_globals:
            return []
        r = self.rg
        out = []
        for _ in range(r.choice([0, 0, 1, 1, 2])):
            pick = r.randrange(9)
            if pick == 0:
                out.append(f'shelf.push({self.lit()})')
            elif pick == 1:
                out.append('shelf.clear()')
            elif pick == 2:
                out.append(f'shelf = [{self.lit()}]')
            elif pick == 3:
                out.append(f'if shelf.len() > 0 {{ shelf[0] = {self.lit()} }}')
            elif pick == 4:
                out.append('tally = tally + shelf.len() + fixed.len()')
            elif pick == 5:
                out.append('tally = tally + 1')
            elif pick == 6:
                out.append(f'slot = Cell({self.lit()}, {self.lit()}, {self.lit()})')
            else:
                saved, self.r = self.r, r
                try:
                    out.append(self.cell_effect('slot'))
                finally:
                    self.r = saved
        return out

    def library(self):
        r = self.r
        decl = {'c': 'c: shared Cell', 'v': 'var v: Cell', 'xs': 'var xs: [String]',
                'f': 'f: func() -> Int', 'k': 'k: String'}
        text = []
        for i in range(r.randint(4, 9)):
            kinds = [k for k in ['k', 'c', 'v', 'xs', 'f'] if r.random() < 0.45]
            if not kinds:
                kinds = ['c']
            stmts = self.body(kinds, self.funcs) + self.global_stmts()
            # A function that takes a string reads it after its changes.
            tail = 'return size(k) + count' if 'k' in kinds else 'return count'
            name = f'lib{i}'
            text.append(f'pub func {name}({", ".join(decl[k] for k in kinds)}) -> Int {{\n    '
                        + '\n    '.join(stmts + [tail]) + '\n}\n')
            self.funcs.append((name, kinds))
        methods = []
        for i in range(r.randint(1, 3)):
            stmts = self.body(['self'], [])
            name = f'meth{i}'
            methods.append(f'    pub func {name}(k: String) -> Int {{\n        '
                           + '\n        '.join(stmts + ['return size(k) + count']) + '\n    }')
            self.methods.append(name)
        drop = r.choice([f'self.c.xs = [{self.lit()}]', f'self.c.s = {self.lit()}',
                         'count = count + 1', f'self.c.inner.t = {self.lit()}'])
        head = LIB_HEAD.replace('%METHODS%', '\n'.join(methods)).replace('%DROP%', drop)
        return (head + '\n' + '\n'.join(text) + self.far_library() + self.loop_library()
                + (GLOBALS_LIB if self.with_globals else ''))

    def loop_library(self):
        """Functions that take a function, and whether each may call it."""
        if not self.loops:
            return ''
        r = self.r3
        text = [LOOP_LIB]
        funcs = []   # (name, calls)
        for i in range(r.randint(4, 8)):
            name = f'run{i}'
            shape = r.choice(['direct', 'direct', 'path', 'loop', 'keep', 'both', 'none', 'later',
                              'hand', 'hand', 'goer', 'sitter'])
            if shape == 'hand' and not funcs:
                shape = 'direct'
            calls = shape in ('direct', 'path', 'loop', 'both', 'goer')
            body = {
                'direct': 'return f() + 1',
                'path': 'if count >= 0 { return f() }\n    return 0',
                'loop': 'for q in store { count = count + f() }\n    return count',
                'keep': 'held = f\n    return 1',
                'both': r.choice(['held = f\n    return f()', 'val n = f()\n    held = f\n    return n']),
                'none': 'return count',
                'later': 'held = func() -> Int { return f() + 1 }\n    return 1',
                'goer': 'return g.go(f)',
                'sitter': 'return g.sit(f)',
            }.get(shape)
            params = 'f: func() -> Int'
            call = f'{name}(%F%)'
            if shape == 'hand':
                other, calls = r.choice(funcs)
                body = f'return {other}(f) + 1'
            if shape == 'goer':
                params = 'g: Goer, f: func() -> Int'
                call = f'{name}({r.choice(["Straight(1)", "Idle(1)"])}, %F%)'
            if shape == 'sitter':
                params = 'g: Sitter, f: func() -> Int'
                call = f'{name}(Still(1), %F%)'
            text.append(f'pub func {name}({params}) -> Int {{\n    {body}\n}}\n')
            if shape not in ('goer', 'sitter'):
                funcs.append((name, calls))
            self.runners.append((call, calls))
        # Methods of a library object, and the interface called directly.
        text.append('pub object Desk {\n    pub val n: Int')
        for i in range(r.randint(1, 3)):
            calls = r.random() < 0.6
            body = 'return f() + self.n' if calls else 'return self.n'
            text.append(f'    pub func work{i}(f: func() -> Int) -> Int {{ {body} }}')
            self.runners.append((f'Desk(1).work{i}(%F%)', calls))
            self.runners.append((f'desk.work{i}(%F%)', calls))
        text.append('}\n')
        self.runners.append(('goer.go(%F%)', True))
        self.runners.append(('sitter.sit(%F%)', False))
        return '\n'.join(text)

    def loop_consumer(self, tests):
        r = self.r3
        out = [APP_HEAD]
        for i in range(tests):
            call, calls = r.choice(self.runners)
            changes = r.random() < 0.6
            named = r.choice(['clear_mine', 'grow_mine']) if changes else 'calm'
            form = r.random()
            if form < 0.4:
                given = named
            elif form < 0.8 or not call.startswith(('run', 'Desk')):
                # (A receiver that is a local is lent to the call, and a
                # library function that keeps what it is given may change
                # anything by its stub: the operand rule's, #1657.)
                given = f'func() -> Int {{ return {named}() }}'
            else:
                # A lambda that gives the function to the library in turn.
                # (One that names no local: a lambda may not capture those.)
                inner, inner_calls = r.choice([x for x in self.runners
                                               if x[0].startswith(('run', 'Desk'))])
                given = f'func() -> Int {{ return {inner.replace("%F%", named)} }}'
                changes = changes and inner_calls
            expr = call.replace('%F%', given)
            where = r.random()
            if where < 0.75:
                stmts = f'    for m in mine {{\n        println(m)\n        println("{{{expr}}} t{i}")\n    }}'
                rejected = calls and changes
            else:
                # No loop is running.
                stmts = f'    for m in mine {{\n        println(m)\n    }}\n    println("{{{expr}}} t{i}")'
                rejected = False
            self.expected[i] = rejected
            out.append(f'''//iron:borrow
func t{i}() {{
    var desk = Desk(2)
    val goer: Goer = {r.choice(["Straight(3)", "Idle(3)"])}
    val sitter: Sitter = Still(3)
    mine.push(name(10))
{stmts}
}}
''')
        out.append('func main() {\n' + '\n'.join(f'    t{i}()' for i in range(tests)) + '\n}\n')
        return '\n'.join(out)

    def far_effect(self, c):
        # The same statements, picked by the stream of the far shapes. A
        # body the consumer gets a copy of cannot name what the library
        # keeps to itself.
        r, self.r = self.r, self.r2
        try:
            while True:
                e = self.cell_effect(c)
                if 'count' not in e:
                    return e
        finally:
            self.r = r

    def far_library(self):
        if not self.far:
            return ''
        return (FAR_LIB.replace('%MARK%', self.far_effect('c'))
                .replace('%POKE%', self.far_effect('self.c'))
                .replace('%GENDROP%', self.far_effect('self.c'))
                .replace('%SECRETDROP%', self.far_effect('self.c')))

    def far_call(self):
        """A call of a far shape: (declarations before it, the call)."""
        r = self.r2
        c = r.choice(['c', 'c', 'd'])
        forms = [
            lambda: (f'var gp = Gen[Int]({c}, 1)', 'poke_any(gp)'),
            lambda: (f'val gd = Gen[Int]({c}, 1)', f'Gen[Int]({c}, 1).t'),
            lambda: (f'var gq = Gen[Int]({c}, 1)', 'gq.poke()'),
            lambda: ('var pm = Plain[Int](1)', f'mark_any(pm, {c})'),
            lambda: ('var pm = Plain[Int](1)', f'pm.mark({c})'),
            lambda: (f'var sp: Poker? = make_secret({c})', 'end_poker(sp)'),
            lambda: ('var lp: Poker = Loud(loud)', 'poke_it(lp)'),
            lambda: (f'val cp = make_secret({c})\n    keep(cp)', 'let_go()'),
        ]
        # In half of the consumers no function names `poke` or `mark`: only
        # the library calls them.
        while True:
            decls, call = r.choice(forms)()
            if self.direct or ('.poke()' not in call and '.mark(' not in call):
                return decls, call

    def consumer(self, tests):
        if self.loops:
            return self.loop_consumer(tests)
        r = self.r
        out = [APP_HEAD]
        if self.far:
            out.append(FAR_APP.replace('%LOUD%', self.r2.choice(
                ['mine.clear()', 'mine.push(name(11))', 'val quiet = mine.len()'])))
        held = ['c.s', 'c.xs[0]', 'c.inner.t', 'd.s', 'd.xs[0]', 'v.s', 'v.xs[0]', 'v.inner.t',
                'xs[0]', 'mine[0]', 's']
        for i in range(tests):
            h = r.choice(held)
            arg = {'c': lambda: r.choice(['c', 'c', 'd']), 'v': lambda: 'v', 'xs': lambda: 'xs',
                   'f': lambda: r.choice(['clear_mine', 'grow_mine', 'calm']),
                   'k': lambda: r.choice(['name(6)', h])}
            form = r.random()
            if form < 0.15 and self.methods:
                recv = r.choice(['c', 'v'])
                k = r.choice(['name(6)', h])
                call = f'{recv}.{r.choice(self.methods)}({k})'
            elif form < 0.25:
                call = r.choice(['Wiper(1, c).n', 'Wiper(1, d).n', 'Counter(2).n'])
            else:
                name, kinds = r.choice(self.funcs)
                call = f'{name}({", ".join(arg[k]() for k in kinds)})'
            # The place held by the operation, or lent to the library's own
            # function when the call names it.
            expr = f'width({h}, {call})' if r.random() < 0.8 else call
            before = ''
            if self.far and self.r2.random() < 0.6:
                decls, call = self.far_call()
                before = f'    {decls}\n'
                expr = f'width({h}, {call})'
            out.append(f'''//iron:borrow
func t{i}() {{
    val c = make_cell(name(1))
    val d = make_cell(name(2))
    var v = Cell(name(3), name(4), name(5))
    var xs = [name(7)]
    val s = name(8)
    mine.push(name(10))
{before}    println("{{{expr}}} t{i}")
}}
''')
        total = tests
        if self.with_globals:
            r = self.rg
            for i in range(tests, tests + 10):
                h = r.choice(['shelf[0]', 'slot.s', 'slot.xs[0]', 'slot.inner.t', 'fixed[0]'])
                arg = {'c': lambda: r.choice(['c', 'c', 'd']), 'v': lambda: 'v', 'xs': lambda: 'xs',
                       'f': lambda: r.choice(['clear_mine', 'grow_mine', 'calm']),
                       'k': lambda: r.choice(['name(6)', h])}
                name, kinds = r.choice(self.funcs)
                call = f'{name}({", ".join(arg[k]() for k in kinds)})'
                if r.random() < 0.35:
                    self.gloops.add(i)
                    over = r.choice(['shelf', 'shelf', 'slot.xs', 'fixed'])
                    line = f'for e in {over} {{ println("{{width(e, {call})}} t{i}") }}'
                else:
                    line = f'println("{{width({h}, {call})}} t{i}")'
                out.append(f'''//iron:borrow
func t{i}() {{
    val c = make_cell(name(1))
    val d = make_cell(name(2))
    var v = Cell(name(3), name(4), name(5))
    var xs = [name(7)]
    mine.push(name(10))
    {line}
}}
''')
            total = tests + 10
        out.append('func main() {\n' + '\n'.join(f'    t{i}()' for i in range(total)) + '\n}\n')
        return '\n'.join(out)


def verdicts(log):
    """The tests an error is reported in, by code: {index: set of codes}."""
    found = {}
    code = None
    for line in log.splitlines():
        m = re.match(r'error\[(E\d+)\]', line)
        if m:
            code = m.group(1)
            continue
        m = re.search(r'\| .* t(\d+)"\)(?: \})?\s*$', line)
        if m and code:
            found.setdefault(int(m.group(1)), set()).add(code)
            code = None
    return found


def run(cmd, cwd):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr


def one(iron, ironc, work, seed, far=False, tests=14, loops=False, with_globals=False):
    d = os.path.join(work, f'seed{seed}')
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(os.path.join(d, 'lib', 'src'))
    g = Gen(seed, far, loops, with_globals)
    lib = g.library()
    app = g.consumer(tests)
    with open(os.path.join(d, 'lib', 'iron.toml'), 'w') as f:
        f.write('[package]\nname = "gen"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(d, 'lib', 'src', 'lib.iron'), 'w') as f:
        f.write(lib)
    with open(os.path.join(d, 'app.iron'), 'w') as f:
        f.write(app)
    env_path = os.path.dirname(iron) + os.pathsep + os.environ.get('PATH', '')
    p = subprocess.run([iron, 'build', '--borrow-check=off'], cwd=os.path.join(d, 'lib'), capture_output=True, text=True,
                       timeout=300, env=dict(os.environ, PATH=env_path))
    if p.returncode != 0:
        return f'seed {seed}: the library does not build\n{p.stdout}{p.stderr}'
    stub = open(os.path.join(d, 'lib', 'target', 'gen.iron-stub')).read()
    with open(os.path.join(d, 'package.iron'), 'w') as f:
        f.write(f'-- @file: "gen.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n{stub}'
                f'-- @file: "app.iron" @line: 1\n{app}')
    with open(os.path.join(d, 'vendored.iron'), 'w') as f:
        f.write(lib + '\n' + app)
    _, with_stub = run([ironc, 'check', '--borrow-check=off', '--packed-source', 'package.iron'], d)
    _, with_source = run([ironc, 'check', '--borrow-check=off', 'vendored.iron'], d)
    a, b = verdicts(with_stub), verdicts(with_source)
    other = sorted({c for v in list(a.values()) + list(b.values()) for c in v} - {'E0377'})
    stray = [l for l in (with_stub + with_source).splitlines()
             if l.startswith('error') and 'E0377' not in l]
    if other or stray:
        return f'seed {seed}: the generated program has another error: {other} {stray[:3]}\n(kept in {d})'
    # A loop over a global the stub build alone rejects is allowed.
    over = [t for t in g.gloops if t in a and t not in b]
    for t in over:
        del a[t]
    if a != b:
        lines = [f'seed {seed}: the stub build and the source build disagree (kept in {d})']
        for t in sorted(set(a) | set(b)):
            if a.get(t) != b.get(t):
                lines.append(f'  t{t}: stub {"rejects" if t in a else "accepts"}, '
                             f'source {"rejects" if t in b else "accepts"}')
        return '\n'.join(lines)
    # What the generator worked out: rejected exactly when the library
    # function may call the function and the function changes the list.
    wrong = [t for t, rejected in sorted(g.expected.items()) if rejected != (t in b)]
    if wrong:
        return (f'seed {seed}: both builds give a verdict the generator does not (kept in {d})\n'
                + '\n'.join(f'  t{t}: {"rejected" if t in b else "accepted"}, expected '
                            f'{"rejected" if g.expected[t] else "accepted"}' for t in wrong))
    shutil.rmtree(d, ignore_errors=True)
    total = tests + (10 if with_globals else 0)
    return (len(a), total - len(a) - len(over), len(over))


def main():
    iron, work, first, last = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    far = '--far' in sys.argv[5:]
    loops = '--loops' in sys.argv[5:]
    with_globals = '--globals' in sys.argv[5:]
    iron = os.path.abspath(iron)
    ironc = os.path.join(os.path.dirname(iron), 'ironc')
    os.makedirs(work, exist_ok=True)
    rejected = accepted = over = 0
    failures = []
    for seed in range(first, last + 1):
        res = one(iron, ironc, work, seed, far, loops=loops, with_globals=with_globals)
        if isinstance(res, str):
            failures.append(res)
            print(res)
        else:
            rejected += res[0]
            accepted += res[1]
            over += res[2]
    if failures:
        print(f'FAIL: {len(failures)} of {last - first + 1} seeds')
        return 1
    mode = (" --far" if far else "") + (" --loops" if loops else "") + (" --globals" if with_globals else "")
    more = f'; {over} loops over a global rejected with the stub alone' if with_globals else ''
    print(f'stub_changes_fuzz OK: seeds {first}-{last}{mode}, {rejected} functions rejected and '
          f'{accepted} accepted, the same with the stub and with the source{more}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
