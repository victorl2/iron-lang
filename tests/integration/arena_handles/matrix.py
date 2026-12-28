#!/usr/bin/env python3
"""An arena lives as long as a handle to it (#3168), and `heap(in: E) T(args)`
evaluates E first (#3169).

Assigning an `Arena` variable destroyed the arena another handle still used.
One program for every combination of

  the place    where the arena lies: a variable, a field, a global, an
               element of a list, a `var` parameter, a `heap` binding, ...
  the change   what gives the place another arena: a call that is lent the
               place, one that replaces what holds it, a closure

is written, with one function for every way of reading the place before the
change and using the arena after it (`READS`). It runs under valgrind: the
value allocated and the capacity are those of the old arena, the place holds
the new one, nothing is read after it was freed and nothing is lost.

Usage: matrix.py IRONC WORKDIR [-j N] [--only TEXT] [--flags "..."]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object Node {
    val size: Int
    init(size: Int) { self.size = size }
}
object H {
    var a: Arena
    init(n: Int) { self.a = Arena(n) }
}
object W {
    var h: H
    init(n: Int) { self.h = H(n) }
}
object Keep { val a: Arena }
enum E {
    Has(Arena),
    No,
}
var g = Arena(1024)
var gh = H(1024)
func same(a: Arena) -> Arena { return a }
func pick(a: Arena, n: Int) -> Arena {
    if n > 0 { return a }
    return Arena(16)
}
func maybe(a: Arena) -> Arena? { return a }
func pair(a: Arena) -> (Arena, Int) { return (a, 1) }
func put(a: Arena, n: Int) -> Int {
    val node = heap(in: a) Node(n)
    return node.size
}
func use(a: Arena, n: Int) -> String {
    val m = put(a, n)
    return "{m} {a.capacity()}"
}
func late(a: Arena, f: func() -> Int) -> String {
    val n = f()
    return use(a, n)
}
func swap(var a: Arena) -> Int {
    a = Arena(4096)
    return 5
}
func swap_h(var h: H) -> Int {
    h = H(4096)
    return 5
}
func swap_w(var w: W) -> Int {
    w = W(4096)
    return 5
}
func swap_list(var xs: [Arena]) -> Int {
    xs.clear()
    xs.push(Arena(4096))
    return 5
}
func swap_map(var m: Map[Int, Arena]) -> Int {
    m.put(1, Arena(4096))
    return 5
}
func swap_g() -> Int {
    g = Arena(4096)
    return 5
}
func swap_gh() -> Int {
    gh = H(4096)
    return 5
}
'''

# name -> (set-up, the place, {change: (set-up, the expression that changes)})
CLOSURE = '''val change = func() -> Int {
    %s = Arena(4096)
    return 5
}'''


def closure(place):
    return (CLOSURE % place, 'change()')


PLACES = {
    'variable': ('var a = Arena(1024)', 'a', {'callee': ('', 'swap(a)'), 'closure': closure('a')}),
    'field': ('var h = H(1024)', 'h.a', {'callee': ('', 'swap(h.a)'), 'holder': ('', 'swap_h(h)'),
                                        'closure': closure('h.a')}),
    'inner_field': ('var w = W(1024)', 'w.h.a', {'callee': ('', 'swap(w.h.a)'),
                                                'holder': ('', 'swap_w(w)')}),
    'global': ('g = Arena(1024)', 'g', {'callee': ('', 'swap_g()'), 'closure': closure('g')}),
    'global_field': ('gh = H(1024)', 'gh.a', {'callee': ('', 'swap_gh()')}),
    'element': ('var xs = [Arena(1024)]', 'xs[0]', {'holder': ('', 'swap_list(xs)')}),
    'map_value': ('var m: Map[Int, Arena] = Map()\nm.put(1, Arena(1024))', 'm.get(1)',
                  {'holder': ('', 'swap_map(m)')}),
    'parameter': (None, 'p', {'callee': ('', 'swap(p)')}),
    'heap': ('var s = heap Arena(1024)\ndefer free s', 's', {'callee': ('', 'swap(s)')}),
}

# name -> the body: P is the place, C the expression that changes it and
# gives 5. What it prints ends with "5 1024", but for `after`.
READS = {
    'bound': 'val b = P\nval n = C\nprintln("{use(b, n)}")',
    'bound_var': 'var b = P\nval n = C\nprintln("{use(b, n)}")\nb = same(b)\nb = b\nb = Arena(8)',
    'copied': 'val b = P.copy()\nval n = C\nprintln("{use(b, n)}")',
    'returned': 'val b = same(P)\nval n = C\nprintln("{use(b, n)}")',
    'returned_twice': 'val b = same(same(P))\nval n = C\nprintln("{use(b, n)}")',
    'operand': 'println("{use(P, C)}")',
    'operand_call': 'println("{use(same(P), C)}")',
    'optional': 'val b = maybe(P)\nval n = C\nif b != null { println("{use(b, n)}") }',
    'tuple': 'val (b, one) = pair(P)\nval n = C\nprintln("{use(b, n)}")',
    'enum': 'val e = E.Has(same(P))\nval n = C\nmatch e {\n    Has(b) -> println("{use(b, n)}")\n    No -> println("no")\n}',
    'list': 'val ys = [same(P)]\nval n = C\nprintln("{use(ys[0], n)}")',
    'object': 'val k = Keep(same(P))\nval n = C\nprintln("{use(k.a, n)}")',
    'shared': 'val b = shared same(P)\nval n = C\nval node = heap(in: b) Node(n)\nprintln("{node.size} {b.capacity()}")',
    'captured': 'val b = P\nval f = func() -> String { return use(b, 5) }\nval n = C\nprintln("{f()}")',
    'block': 'val k = P\nin P {\n    val n = C\n    val node = heap Node(n)\n    println("{node.size} {k.capacity()} {k.used() > 0}")\n}',
    'block_alone': 'in P {\n    val n = C\n    val node = heap Node(n)\n    println("{node.size} 1024")\n}',
    'block_call': 'in same(P) {\n    val n = C\n    val node = heap Node(n)\n    println("{node.size} 1024")\n}',
    'alloc': 'val node = heap(in: P) Node(C)\nprintln("{node.size} 1024")',
    'alloc_kept': 'val k = P\nval node = heap(in: P) Node(C)\nprintln("{node.size} {k.capacity()} {k.used() > 0}")',
    'alloc_call': 'val node = heap(in: pick(P, 1)) Node(C)\nprintln("{node.size} 1024")',
    'alloc_loop': 'for i in range(3) {\n    val made = heap(in: Arena(64)) Node(i)\n    val node = heap(in: P) Node(C)\n'
                  '    if made.size == 2 { println("{node.size} 1024") }\n}',
    'loop': 'val b = P\nfor i in range(3) {\n    val c = b\n    val n = C\n    if i < 2 { continue }\n    println("{use(c, n)}")\n}',
}


def indent(text, by='    '):
    return '\n'.join(by + l if l else l for l in text.split('\n'))


def program(place, change):
    setup, p, changes = PLACES[place]
    extra, c = changes[change]
    out, calls = [HEAD], []
    for name, body in READS.items():
        # (the arena of a field has one owner, E0286: a call hands out a count)
        if 'field' in place:
            body = body.replace('= P\n', '= same(P)\n').replace('P.copy()', 'same(P)')
        text = '\n'.join(x for x in (setup, extra) if x) + '\n' if setup else (extra + '\n' if extra else '')
        text += body.replace('P', '\0').replace('C', '\1').replace('\0', p).replace('\1', c) \
            if name != 'enum' else body.replace('(P)', '(' + p + ')').replace('= C', '= ' + c)
        after = '\nprintln("  {%s.capacity()} {%s.used()}")' % (p, p)
        if setup is None:
            out.append('func r_%s(var p: Arena) {\n%s\n}' % (name, indent(text + after)))
            calls += ['var a_%s = Arena(1024)' % name, 'r_%s(a_%s)' % (name, name)]
        else:
            out.append('func r_%s() {\n%s\n}' % (name, indent(text + after)))
            calls.append('r_%s()' % name)
    out.append('func main() {\n%s\n}\n' % indent('\n'.join(calls)))
    return '\n'.join(out)


def expected():
    out = []
    for name in READS:
        out += ['5 1024' + (' true' if name in ('block', 'alloc_kept') else ''), '  4096 0']
    return '\n'.join(out) + '\n'


def main():
    args = sys.argv[1:]
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    opt = dict(zip(args[2::2], args[3::2]))
    os.makedirs(work, exist_ok=True)
    env = dict(os.environ, IRON_OFFLINE='1')

    def one(cell):
        place, change = cell
        name = '%s_%s' % cell
        src, exe = os.path.join(work, name + '.iron'), os.path.join(work, name)
        with open(src, 'w') as f:
            f.write(program(place, change))
        b = subprocess.run([ironc, 'build', *opt.get('--flags', '').split(), src, '-o', exe], cwd=work, env=env,
                           capture_output=True, text=True, errors='replace')
        if b.returncode:
            return name, 'does not build:\n' + (b.stdout + b.stderr)[:2000]
        r = subprocess.run(['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite,possible',
                            '--error-exitcode=99', exe], capture_output=True, text=True, errors='replace')
        os.remove(exe)
        if r.returncode or r.stdout != expected():
            return name, 'exit %d\n%s\n%s' % (r.returncode, r.stdout[:3000], r.stderr[:3000])
        return name, None

    cells = [(p, c) for p in PLACES for c in PLACES[p][2] if opt.get('--only', '') in '%s_%s' % (p, c)]
    with ThreadPoolExecutor(int(opt.get('-j', '1'))) as pool:
        bad = [r for r in pool.map(one, cells) if r[1]]
    for name, why in bad:
        print('FAIL %s: %s' % (name, why))
    print('arena_handles %s: %d programs of %d reads, %d failed'
          % ('FAILED' if bad else 'OK', len(cells), len(READS), len(bad)))
    return 1 if bad else 0


sys.exit(main())
