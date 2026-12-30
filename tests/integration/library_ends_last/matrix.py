#!/usr/bin/env python3
"""A library ends after the program that uses it, and a `drop` block that
runs then calls code of the program (#3220).

The globals of the program had been released the plain way by then, so the
code read freed memory. They end where they are now, as they do when the
program itself has a `drop` block (7.1), and so do those of a library, which
ends before the libraries it was initialized after. One program for every
combination of

  kind    what the global G is: a handle, a string, a list, a map, ...
  route   how the library `hook` reaches the code that names G when it ends:
          `function`  a function value of the program, called by a block
          `capture`   the `drop` block of an object of the program, which a
                      function value that a global of `hook` holds captured:
                      `hook` runs no block of its own
          `library`   a function value that calls a function of a second
                      library, `store`, which G is a global of
  use     `read`, or `write` (G or a part of it is changed, then read)

Each is built without the checker against the libraries, and as one program
from their source: both run without a memory error, end in the same way and
print the same. (A program cannot implement an interface of a library,
E0339, so a function value is the only way back into it.)

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--shard K/N]
"""
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HOOK = '''pub object Hook {
    val f: func() -> Void
    pub init(f: func() -> Void) { self.f = f }
    drop { self.f() }
}
var hook: Hook? = null
var funcs: [func() -> Void] = []
pub func at_exit(f: func() -> Void) { hook = Hook(f) }
pub func keep_func(f: func() -> Void) { funcs.push(f) }
'''

TYPES = '''object Item { var n: Int
    var s: String
    init(n: Int) { self.n = n
        self.s = text(n) } }
interface Named { func name() -> String }
object Dog impl Named { var s: String
    init(n: Int) { self.s = text(n) }
    func name() -> String { return self.s } }
enum Shape { Dot, Word(String) }
object Pair { var a: Item
    var h: shared Item
    init(n: Int) { self.a = Item(n)
        self.h = shared Item(n) } }
func text(i: Int) -> String { return "name {i} long enough for the heap" }
'''

# kind -> the type and the value of G, what `read` prints, what `write` does
KINDS = {
    'handle': ('shared Item', 'shared Item(3)', 'println("{G.n} [{G.s}]")', 'G.n = 4\n    G.s = text(4)'),
    'handle_assigned': ('shared Item', 'shared Item(3)', 'println("{G.n} [{G.s}]")', 'G = shared Item(5)'),
    'object': ('Item', 'Item(3)', 'println("{G.n} [{G.s}]")', 'G.s = text(4)'),
    'nested': ('Pair', 'Pair(3)', 'println("[{G.a.s}] {G.h.n} [{G.h.s}]")', 'G.h.s = text(4)'),
    'string': ('String', 'text(3)', 'println("[{G}]")', 'G = text(4)'),
    'list': ('[String]', '[text(1), text(2)]',
             'println("{G.len()}")\n    for s in G { println(s) }', 'G.push(text(4))'),
    'numbers': ('[Int]', '[1, 2, 3]', 'println("{G.len()}")\n    for i in G { println("{i}") }', 'G.push(4)'),
    'handles': ('[shared Item]', '[shared Item(1), shared Item(2)]',
                'println("{G.len()}")\n    for h in G { println(h.s) }', 'G.push(shared Item(4))'),
    'optional': ('shared Item?', 'shared Item(3)',
                 'val h = G\n    if h != null { println("{h.n} [{h.s}]") } else { println("null") }',
                 'G = null'),
    'fixed': ('[String; 2]', '[text(1), text(2)]', 'println("[{G[0]}] [{G[1]}]")', 'G[0] = text(4)'),
    'tuple': ('(Int, String)', '(3, text(3))', 'val (n, s) = G\n    println("{n} [{s}]")', 'G = (4, text(4))'),
    'enum': ('Shape', 'Shape.Word(text(3))',
             'match G {\n        Shape.Dot -> { println("dot") }\n        Shape.Word(w) -> { println("[{w}]") }\n    }',
             'G = Shape.Word(text(4))'),
    'interface': ('Named', 'Dog(3)', 'println("[{G.name()}]")', None),
    'map': ('Map[String, String]', 'one_map()',
            'println("{G.len()}")\n    for k in G.keys() { println(k) }', 'G.put(text(4), text(5))'),
    'weak': ('weak Item', 'target.weak()',
             'val h = G.shared()\n    if h != null { println(h.s) } else { println("null") }', None),
    'plain_function': ('func() -> String', 'plain', 'println("[{G()}]")', None),
    'closure': ('func() -> String', 'made()', 'println("[{G()}]")', None),
    'channel': ('Channel[String]', 'Channel(2)', 'G.send(text(1))\n    println("sent")', None),
}
EXTRA = {
    'map': '''func one_map() -> Map[String, String] {
    var m: Map[String, String] = Map()
    m.put(text(1), text(2))
    return m
}
''',
    'plain_function': 'func plain() -> String { return text(3) }\n',
    'closure': '''func made() -> func() -> String {
    val h = shared Item(3)
    return func() -> String { return h.s }
}
''',
    'weak': 'val target = shared Item(3)\n',
}
ROUTES = ('function', 'capture', 'library')
# A library uses no other module.
NO_LIBRARY = ('map', 'channel')

CAPTURE = '''object Ender { var k: Int
    init(k: Int) { self.k = k }
    drop { println("block")
        use_g() } }
func give() {
    val e = shared Ender(7)
    keep_func(func() -> Void { println("{e.k}") })
}
'''


def global_text(kind, use, pub):
    ty, value, read, write = KINDS[kind]
    body = read if use == 'read' else write + '\n    ' + read
    return '%svar the_g: %s = %s\n%sfunc use_g() {\n    %s\n}\n' % (
        EXTRA.get(kind, ''), ty, value, 'pub ' if pub else '', body.replace('G', 'the_g'))


def program(kind, use, route):
    """The program, and the source of `store` or None."""
    here = TYPES + global_text(kind, use, route == 'library')
    if route == 'library':
        return ('func main() {\n    at_exit(func() -> Void { use_g() })\n    use_g()\n    println("end")\n}\n', here)
    more, start = {
        'function': ('', 'at_exit(func() -> Void { use_g() })'),
        'capture': (CAPTURE, 'give()'),
    }[route]
    return here + more + 'func main() {\n    %s\n    use_g()\n    println("end")\n}\n' % start, None


def run(cmd, cwd, **kw):
    return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=600, **kw)


def build_library(ironc, name, source, at):
    """Builds `source` in the directory `at`; its stub's text."""
    os.makedirs(os.path.join(at, 'src'))
    open(os.path.join(at, 'iron.toml'), 'w').write(
        '[package]\nname = "%s"\nversion = "0.1.0"\ntype = "lib"\nborrow_check = "off"\n' % name)
    open(os.path.join(at, 'src', 'lib.iron'), 'w').write(source)
    env = dict(os.environ, PATH=os.path.dirname(ironc) + os.pathsep + os.environ['PATH'])
    done = run([os.path.join(os.path.dirname(ironc), 'iron'), 'build'], at, env=env)
    stub = os.path.join(at, 'target', name + '.iron-stub')
    if done.returncode or not os.path.exists(stub):
        raise RuntimeError('the library %s does not build:\n%s%s' % (name, done.stdout, done.stderr))
    return open(stub).read()


def outcome(ironc, args, binary, cwd, leaks):
    """(exit code, output, stop), or an error text."""
    done = run([ironc, 'build', '--borrow-check=off'] + args + ['-o', binary], cwd)
    if done.returncode:
        return None, 'does not build:\n' + done.stdout + done.stderr
    # (What a block puts into a value that has ended is not ended again.)
    ran = run(['valgrind', '-q', '--error-exitcode=77', '--errors-for-leak-kinds=definite',
               '--leak-check=' + ('full' if leaks else 'no'), './' + binary], cwd)
    if 'Invalid ' in ran.stderr or ran.returncode == 77:
        return None, 'memory error:\n' + ran.stderr[:1500]
    stop = [l for l in ran.stderr.splitlines() if l and not l.startswith('==')]
    return (ran.returncode, ran.stdout, stop[:1]), None


def cell(ironc, work, hook, name):
    kind, use, route = name.split('-')
    at = os.path.join(work, name)
    os.makedirs(at)
    source, store = program(kind, use, route)
    try:
        stubs, args = [('hook', hook)], ['-L' + os.path.join(work, 'hook', 'target'), '-lhook']
        if store:
            stubs.append(('store', build_library(ironc, 'store', store, os.path.join(at, 'store'))))
            args = ['-Lstore/target', '-lstore'] + args
        packed = ''.join('-- @file: "%s.iron-stub" @line: 1 @lines: %d\n%s' % (n, s.count('\n'), s) for n, s in stubs)
        open(os.path.join(at, 'packed.iron'), 'w').write(packed + '-- @file: "p.iron" @line: 1\n' + source)
        open(os.path.join(at, 'one.iron'), 'w').write(HOOK + (store or '') + source)
        one, wrong = outcome(ironc, ['one.iron'], 'one', at, use == 'read')
        if wrong:
            return name, 'from source, ' + wrong
        split, wrong = outcome(ironc, ['--packed-source', 'packed.iron'] + args, 'split', at, use == 'read')
        if wrong:
            return name, 'with the libraries, ' + wrong
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        return name, str(e)
    if split != one:
        return name, 'the source gives %r,\nthe libraries %r' % (one, split)
    if one[0] == 0 and one[1].split('end\n')[-1] == '':
        return name, 'nothing ran after the end: %r' % (one,)
    shutil.rmtree(at)
    return name, None if one[0] == 0 else 'STOP'


def main():
    args = sys.argv[1:]
    jobs, only, shard = 1, '', (0, 1)
    if '-j' in args:
        i = args.index('-j'); jobs = int(args[i + 1]); del args[i:i + 2]
    if '--only' in args:
        i = args.index('--only'); only = args[i + 1]; del args[i:i + 2]
    if '--shard' in args:
        i = args.index('--shard'); shard = tuple(int(x) for x in args[i + 1].split('/')); del args[i:i + 2]
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    if not shutil.which('valgrind'):
        print('library_ends_last_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    names = ['%s-%s-%s' % (k, u, r) for k in KINDS for u in ('read', 'write') if u == 'read' or KINDS[k][3]
             for r in ROUTES if r != 'library' or k not in NO_LIBRARY]
    names = [n for i, n in enumerate(names) if only in n and i % shard[1] == shard[0]]
    hook = build_library(ironc, 'hook', HOOK, os.path.join(work, 'hook'))
    bad, stops = 0, []
    with ThreadPoolExecutor(jobs) as pool:
        for name, wrong in pool.map(lambda n: cell(ironc, work, hook, n), names):
            if wrong == 'STOP':
                stops.append(name)
            elif wrong:
                bad += 1
                print('FAIL %s: %s' % (name, wrong))
    # A channel that has ended, and a function value whose captures have,
    # stop the program (7.1), and nothing else here.
    for name in stops:
        if name.split('-')[0] not in ('channel', 'closure'):
            bad += 1
            print('FAIL %s: stopped' % name)
    if bad or not names:
        print('library_ends_last_matrix: %d of %d programs failed' % (bad, len(names)))
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print('library_ends_last_matrix OK (%d programs, %d of them stop at a value that has ended)' % (len(names), len(stops)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
