#!/usr/bin/env python3
"""What a closure made inside a compiled library reaches (#3712).

A closure's type does not show what it captured. The thread rule reads that
off the lambdas of the program, and the stub of a library has no bodies: it
states what each of the library's closures captures. Every program here is a
library and a consumer, for each kind of value a closure captures (CAPTURES),
each way it leaves the library (ROUTES) and each use of it beside a task
(USES). It is checked against the stub and with the library's source in the
same program, and must get the same verdict from both; a use that races must
be refused by both, and one that does not must be accepted when the source
build accepts it.

Usage: stub_closure_matrix.py BUILD_DIR [-j N] [--keep DIR] [CELL...]
       CELL is CAPTURE.ROUTE.USE, where any part may be `*`, or a name of
       MORE
"""
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIBRARY = '''pub object Acc {
    pub var v: Int
    pub init(v: Int) { self.v = v }
}
'''
CALLS = 'pub func other() -> Int { return 1 }\n'

# name: (declarations, parameter, before the closure, in it, what the consumer
# gives; None: nothing, the object is the library's own)
CAPTURES = {
    'function': ('', 'f: func() -> Void', '', 'f()', 'func() { c.v += 1 }'),
    'handle': ('', 'a: shared Acc', '', 'a.v += n', 'c'),
    'weak': ('', 'a: weak Acc', '', 'val s = a.shared()\nif s != null { s.v += n }', 'c.weak()'),
    'holder': ('object Holder { val a: shared Acc }\n', 'a: shared Acc', 'val h = Holder(a)', 'h.a.v += n', 'c'),
    'shared_holder': ('object Holder {\n    var a: shared Acc\n    init(a: shared Acc) { self.a = a }\n}\n',
                      'a: shared Acc', 'val h = shared Holder(a)', 'h.a.v += n', 'c'),
    'function_holder': ('object Steps {\n    val f: func() -> Void\n    readonly func go() { self.f() }\n}\n',
                        'f: func() -> Void', 'val h = Steps(f)', 'h.go()', 'func() { c.v += 1 }'),
    'list': ('object Steps {\n    val fs: [func() -> Void]\n'
             '    init(fs: [func() -> Void]) { self.fs = fs.copy() }\n'
             '    readonly func go() { for f in self.fs { f() } }\n}\n',
             'fs: [func() -> Void]', 'val h = shared Steps(fs)', 'h.go()', '[func() { c.v += 1 }]'),
    'enum': ('enum Step { One(func() -> Void), None }\n', 'f: func() -> Void', 'val e = Step.One(f)',
             'match e {\n    Step.One(k) -> { k() }\n    Step.None -> {}\n}', 'func() { c.v += 1 }'),
    'tuple': ('', 'f: func() -> Void', 'val e = (f, 1)', 'val (k, _) = e\nk()', 'func() { c.v += 1 }'),
    'generic': ('pub object Pair[T] {\n    pub val a: T\n}\n', 'a: shared Acc', 'val p = Pair[shared Acc](a)',
                'p.a.v += n', 'c'),
    'private_generic': ('object Pair[T] {\n    val a: T\n}\n', 'a: shared Acc', 'val p = shared Pair[shared Acc](a)',
                        'p.a.v += n', 'c'),
    'var': ('', 'a: shared Acc', 'var k = a\nif a.v > 9 { k = shared Acc(1) }', 'k.v += n', 'c'),
    'interface': ('interface Step { func go() }\n'
                  'object Keep impl Step {\n    val f: func() -> Void\n    func go() { self.f() }\n}\n',
                  'f: func() -> Void', 'var r: Step = Keep(f)\nif 1 > 2 { r = Keep(f) }', 'r.go()', 'func() { c.v += 1 }'),
    'closure': ('', 'f: func() -> Void', 'val k = func(a: Int, b: Int) { f() }', 'k(n, n)', 'func() { c.v += 1 }'),
    'global': ('pub val home = shared Acc(0)\n', None, '', 'home.v += n', None),
}

FN = 'func(Int) -> Void'
# name: (declarations, the library's function (PARAM, BEFORE and CLOSURE are
# put in), what the consumer writes to have it (GIVEN), and to call it)
ROUTES = {
    'result': ('', f'pub func make(PARAM) -> {FN} {{\nBEFORE\nreturn CLOSURE\n}}\n', 'val g = make(GIVEN)', 'g(1)'),
    'threaded': ('', f'func inner(PARAM) -> {FN} {{\nBEFORE\nreturn CLOSURE\n}}\n'
                 f'pub func make(PARAM) -> {FN} {{ return inner(ARGS) }}\n', 'val g = make(GIVEN)', 'g(1)'),
    'field': (f'pub object Job {{\n    val go: {FN}\n    init(go: {FN}) {{ self.go = go }}\n'
              '    pub readonly func run(n: Int) { self.go(n) }\n}\n',
              'pub func make(PARAM) -> Job {\nBEFORE\nreturn Job(CLOSURE)\n}\n', 'val g = make(GIVEN)', 'g.run(1)'),
    'element': ('', f'pub func make(PARAM) -> [{FN}] {{\nBEFORE\nval l: {FN} = CLOSURE\nreturn [l]\n}}\n',
                'val gs = make(GIVEN)', 'for g in gs { g(1) }'),
    'part': ('', f'pub func make(PARAM) -> ({FN}, Int) {{\nBEFORE\nval l: {FN} = CLOSURE\nreturn (l, 1)\n}}\n',
             'val (g, _) = make(GIVEN)', 'g(1)'),
    'payload': (f'pub enum Got {{ Some({FN}), None }}\n',
                f'pub func make(PARAM) -> Got {{\nBEFORE\nval l: {FN} = CLOSURE\nreturn Got.Some(l)\n}}\n',
                'val e = make(GIVEN)', 'match e {\n    Got.Some(g) -> { g(1) }\n    Got.None -> {}\n}'),
    'interface': (f'pub interface Work {{ func work(n: Int) }}\nobject Does impl Work {{\n    val go: {FN}\n'
                  f'    init(go: {FN}) {{ self.go = go }}\n    func work(n: Int) {{ self.go(n) }}\n}}\n',
                  'pub func make(PARAM) -> Work {\nBEFORE\nreturn Does(CLOSURE)\n}\n', 'var g = make(GIVEN)',
                  'g.work(1)'),
    'method': ('pub object Maker {\n    pub var k: Int\n    pub init(k: Int) { self.k = k }\n'
               f'    pub func make(PARAM) -> {FN} {{\nBEFORE\nreturn CLOSURE\n}}\n}}\n', '',
               'var m = Maker(1)\nval g = m.make(GIVEN)', 'g(1)'),
    'callback': ('', f'pub func give(PARAM_ to: func({FN}) -> Void) {{\nBEFORE\nval l: {FN} = CLOSURE\nto(l)\n}}\n',
                 None, 'g(1)'),
    'kept': (f'var kept: [{FN}] = []\npub func fire(n: Int) {{ for k in kept {{ k(n) }} }}\n',
             'pub func make(PARAM) {\nBEFORE\nkept.push(CLOSURE)\n}\n', 'make(GIVEN)', 'fire(1)'),
}

PROGRAM = '''object Log {
    var n: Int
    init(n: Int) { self.n = n }
}
func see(c: shared Acc) -> Int {
    var s = 0
    for i in range(20000) { s += c.v }
    println("saw {s >= 0}")
    return s
}
func see_log(c: shared Log) -> Int {
    var s = 0
    for i in range(20000) { s += c.n }
    return s
}
'''
# name: (does it race, the statements; CALL is the call of the closure)
USES = {
    'beside': (True, 'val t = spawn("t") { return see(c) }\nfor i in range(20000) { CALL }\nval r = await t'),
    'in_task': (True, 'val t = spawn("t") {\nfor i in range(20000) { CALL }\nreturn 1\n}\nval q = see(c)\nval r = await t'),
    'after': (False, 'val t = spawn("t") { return see(c) }\nval r = await t\nfor i in range(20000) { CALL }'),
    'apart': (False, 'val l = shared Log(0)\nval t = spawn("t") { return see_log(l) }\n'
              'for i in range(20000) { CALL }\nval r = await t'),
}


CELL = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
func see(c: shared Cell) -> Int {
    var s = 0
    for i in range(20000) { s += c.v }
    println("saw {s >= 0}")
    return s
}
'''
COUNTER = '''pub func counter() -> func(Int) -> Int {
    var n = 0
    return func(d: Int) -> Int { n += d return n }
}
'''
HELD = '''object Held {
    val f: func(Int) -> Int
    init(f: func(Int) -> Int) { self.f = f }
}
'''
LOCKED = '''pub func other(f: threadsafe func() -> Void) -> threadsafe func(Int) -> Void {
    return func(n: Int) { for i in range(n) { f() } }
}
'''
# Programs outside the table: the library, the consumer, what every checked
# mode says of them.
MORE = {
    # A lock on one side only.
    'locked_one_side': (LOCKED, CELL + '''object D { val c: shared Cell }
func main() {
    val c = shared Cell(0)
    val m = Mutex[D](D(c))
    val g = other(func() { val l = m.lock() val d = l.get() d.c.v += 1 })
    val t = spawn("t") { return see(c) }
    g(20000)
    println("{await t}")
}
''', 'E0379'),
    # A `var` that the closure keeps, used by two threads.
    'state_in_a_channel': (COUNTER, HELD + '''func main() {
    val h = Held(counter())
    val ch = Channel[Held](4)
    val t = spawn("t") { val k = ch.recv() return k.f(1) }
    ch.send(h)
    println("{h.f(2)}")
    println("{await t}")
}
''', 'E0379 E0380'),
    'state_in_a_lock': (COUNTER, HELD + '''func main() {
    val h = Held(counter())
    val m = Mutex[Held](h)
    val t = spawn("t") { val l = m.lock() val k = l.get() return k.f(1) }
    println("{h.f(2)}")
    println("{await t}")
}
''', 'E0379 E0380'),
    'state_alone': (COUNTER, '''func main() {
    val g = counter()
    val t = spawn("t") { return 1 }
    println("{g(2)}")
    println("{await t}")
}
''', 'ok'),
    # The closure is the program's, and the library keeps it and runs it.
    'given_and_kept': ('''var kept: [func() -> Void] = []
pub func keep(f: func() -> Void) { kept.push(f) }
pub func fire() { for k in kept { k() } }
''', CELL + '''func main() {
    val c = shared Cell(0)
    keep(func() { for i in range(20000) { c.v += 1 } })
    val t = spawn("t") { return see(c) }
    fire()
    println("{await t}")
}
''', 'E0379'),
    # What the library keeps is of another type than the closure that would race.
    'kept_of_another_type': ('''var kept: [func(Int, Int) -> Void] = []
pub func keep(f: func(Int, Int) -> Void) { kept.push(f) }
pub func fire() { for k in kept { k(1, 2) } }
''', CELL + '''func main() {
    val c = shared Cell(0)
    val g = func() { c.v += 1 }
    g()
    keep(func(a: Int, b: Int) { println("{a + b}") })
    val t = spawn("t") { return see(c) }
    fire()
    println("{await t}")
}
''', 'ok'),
    # The library's closure captures nothing of the program's.
    'nothing_captured': ('pub func plain() -> func(Int) -> Void { return func(n: Int) { println("{n}") } }\n', CELL +
                         '''func main() {
    val c = shared Cell(0)
    val g = plain()
    val t = spawn("t") { return see(c) }
    g(1)
    println("{await t}")
}
''', 'ok'),
}


def indent(text):
    return ''.join(f'    {l}\n' for l in text.split('\n') if l)


def library_of(capture, route):
    decls, param, before, body, _ = CAPTURES[capture]
    more, make, _, _ = ROUTES[route]
    closure = 'func(n: Int) {\n' + indent(body) + '}'
    name = param.split(':')[0] if param else ''
    text = LIBRARY + decls + more + make
    for word, by in (('PARAM_', param + ',' if param else ''), ('PARAM', param or ''), ('ARGS', name),
                     ('BEFORE', before), ('CLOSURE', closure)):
        text = text.replace(word, by)
    return text


def program_of(capture, route, use):
    given = CAPTURES[capture][4]
    _, _, have, call = ROUTES[route]
    made = 'val c = home' if given is None else 'val c = shared Acc(0)'
    body = USES[use][1].replace('CALL', call) + '\nprintln("{r}")'
    if have is None:
        first = '' if given is None else given + ', '
        text = f'{made}\ngive({first}func(g: {FN}) {{\n{indent(body)}}})'
    else:
        text = f'{made}\n{have.replace("GIVEN", given or "")}\n{body}'
    return PROGRAM + 'func main() {\n' + indent(text) + '}\n'


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=600, **kw)


class Library:
    def __init__(self, tools, work, name):
        self.source = MORE[name][0] if name in MORE else library_of(*name.split('.'))
        self.dir = os.path.join(work, name)
        os.makedirs(os.path.join(self.dir, 'src'))
        with open(os.path.join(self.dir, 'iron.toml'), 'w') as f:
            f.write('[package]\nname = "svc"\nversion = "0.1.0"\ntype = "lib"\n')
        with open(os.path.join(self.dir, 'src', 'lib.iron'), 'w') as f:
            f.write(self.source)
        r = run([os.path.join(tools, 'iron'), 'build'], cwd=self.dir)
        self.error = r.stdout if r.returncode else None
        if not self.error:
            with open(os.path.join(self.dir, 'target', 'svc.iron-stub')) as f:
                self.stub = f.read()


def packed(stub, app):
    return (f'-- @file: "svc.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n{stub}'
            f'-- @file: "app.iron" @line: 1\n{app}')


def verdict(tools, path, mode, stub):
    r = run([os.path.join(tools, 'ironc'), 'check', '--no-borrow-cache', f'--borrow-check={mode}'] +
            (['--packed-source'] if stub else []) + [path])
    codes = sorted(set(re.findall(r'^error\[(E\d+)\]', r.stdout, re.M)))
    if r.returncode and not codes:
        codes = ['crash']
    return ' '.join(codes) or 'ok', r.stdout


def cell(tools, lib, name, use):
    app = MORE[name][1] if name in MORE else program_of(*name.split('.'))
    text = {'stub': packed(lib.stub, app), 'source': lib.source + app}
    path = {}
    for side in text:
        path[side] = os.path.join(lib.dir, f'{use}-{side}.iron')
        with open(path[side], 'w') as f:
            f.write(text[side])
    races = USES[use][0] if name not in MORE else MORE[name][2] != 'ok'
    problems = []
    for mode in ('off', 'on', 'strict'):
        got = {side: verdict(tools, path[side], mode, side == 'stub') for side in text}
        s, o = got['stub'][0], got['source'][0]
        if name in MORE and mode != 'off' and s != MORE[name][2]:
            problems.append(f'{name} {mode}: {s} against the stub, {MORE[name][2]} expected\n' + got['stub'][1])
        if name.split('.')[1:2] == ['kept']:
            # (The stub says that `make` may change anything, #3851.)
            s = ' '.join(c for c in s.split() if c != 'E0377') or 'ok'
        bad = [v for v in (s, o) if set(v.split()) - {'ok', 'E0379', 'E0380'}]
        if bad:
            problems.append(f'{name} {mode}: not a verdict of the thread rule\n' + got['stub'][1] + got['source'][1])
        elif s != o:
            problems.append(f'{name} {mode}: {s} against the stub, {o} with the source\n' + got['stub'][1])
        elif mode != 'off' and races and s == 'ok':
            problems.append(f'{name} {mode}: a race is accepted')
        elif mode != 'off' and not races and s != 'ok':
            problems.append(f'OVER {name} {mode}: {s}')
    return problems


def without_closures(stub):
    return re.sub(r'^func __iron_changes_closure_\w+\(.*\) \{\n\}\n\n', '', stub, flags=re.M)


def other_stubs(tools, work):
    """A stub of before format 16 does not say what its closures capture, and one
    that cannot name a type says so: a function value may then reach anything.
    And a verdict in the borrow cache does not outlive the line it was read from."""
    name = 'function.result'
    lib = Library(tools, os.path.join(work, 'other'), name)
    app = {u: program_of(*name.split('.'), u) for u in USES}
    silent = without_closures(lib.stub)
    problems = [] if silent != lib.stub else ['the stub states no closure']
    old = silent.replace('-- iron-stub-borrow: 16\n', '-- iron-stub-borrow: 15\n')
    unnamed = silent.replace('\npub object Acc', '\nfunc __iron_changes_closure_svc_0() {\n}\n\npub object Acc', 1)
    path = os.path.join(lib.dir, 'p.iron')

    def check(text, *flags):
        with open(path, 'w') as f:
            f.write(text)
        r = run([os.path.join(tools, 'ironc'), 'check', '--borrow-check=on', '--packed-source', *flags, path])
        return ' '.join(sorted(set(re.findall(r'^error\[(E\d+)\]', r.stdout, re.M)))) or ('ok' if not r.returncode else 'crash')

    for what, stub in (('format 15', old), ('unnamed', unnamed)):
        if stub == silent:
            problems.append(f'{what}: the stub was not changed')
        for use, want in (('beside', 'E0379'), ('after', 'ok')):
            got = check(packed(stub, app[use]))
            if got != want:
                problems.append(f'{what} {use}: {got}, not {want}')
    os.environ['IRON_BORROW_CACHE_MIN_FUNCS'] = '0'
    cache = os.path.join(lib.dir, 'cache')
    for stub, want in ((silent, 'ok'), (silent, 'ok'), (lib.stub, 'E0379'), (lib.stub, 'E0379'), (silent, 'ok')):
        got = check(packed(stub, app['beside']), f'--borrow-cache-dir={cache}')
        if got != want:
            problems.append(f'cache: {got}, not {want}')
    if not os.path.isdir(cache) or not os.listdir(cache):
        problems.append('cache: nothing was stored')
    return problems


# Correct programs the thread rule refuses with the library's source too.
OVER = set()


def main():
    args = sys.argv[1:]
    jobs, keep = 4, None
    if '-j' in args:
        i = args.index('-j')
        jobs = int(args[i + 1])
        del args[i:i + 2]
    if '--keep' in args:
        i = args.index('--keep')
        keep = os.path.abspath(args[i + 1])
        del args[i:i + 2]
    tools = os.path.abspath(args.pop(0))
    wanted = args or ['*']
    names = [f'{c}.{r}.{u}' for c in CAPTURES for r in ROUTES for u in USES]
    names += list(MORE)
    names = [n for n in names if any(fnmatch.fnmatch(n, w) for w in wanted)]
    if not names:
        sys.exit('no such cell')
    work = keep or tempfile.mkdtemp(prefix='iron-stub-closures-')
    os.makedirs(work, exist_ok=True)
    of = {n: n if n in MORE else n.rsplit('.', 1)[0] for n in names}
    pairs = sorted(set(of.values()))
    failed, over = [], set()
    try:
        if not args:
            failed += other_stubs(tools, work)
        with ThreadPoolExecutor(jobs) as pool:
            libs = dict(zip(pairs, pool.map(lambda p: Library(tools, work, p), pairs)))
            broken = [f'{p}: the library does not build\n{l.error}' for p, l in libs.items() if l.error]
            if broken:
                sys.exit('\n'.join(broken))
            for problems in pool.map(lambda n: cell(tools, libs[of[n]], n, n.split('.')[-1]), names):
                for p in problems:
                    if p.startswith('OVER '):
                        over.add(p.split()[1])
                        if p.split()[1] in OVER:
                            continue
                    failed.append(p)
    finally:
        if not keep:
            shutil.rmtree(work, ignore_errors=True)
    failed += [f'{n}: accepted now, take it out of OVER' for n in sorted(OVER & set(names)) if n not in over]
    for p in failed:
        print('FAIL', p)
    print(f'{len(names)} programs, {len(pairs)} libraries, {len(over)} correct ones refused by both builds, '
          f'{len(failed)} failures')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
