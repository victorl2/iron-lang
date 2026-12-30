#!/usr/bin/env python3
"""A value moved out of a variable with `take()` is read from storage of its own (#3830).

The value was the read of the variable, and the address of that read is the
address of the variable: a function lent the moved value, a method called on
it or a task that captured it read the variable, which `take()` had zeroed or
the program had assigned again.

One program for every kind of value, with every way of using the moved value:

  kind  a `nocopy` object of numbers, an object that holds one, one with a
        `drop` block, one that owns a String or a list, an optional, an enum
        and a tuple that hold one, an interface value
  way   lent from a `val` or a `var`, without a binding, on one path only, in
        a loop, after a second move, in an exchange of two variables, to a
        method, a function value, a generic function or a task, returned,
        stored in a field or a list

Every way prints what the variable held when it was moved.

  taken_value_matrix.py IRONC WORK [-j N]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor


def nocopy(extra_field='', extra_init='', extra=''):
    return f'''nocopy object T {{
    var n: Int
    var m: Int
{extra_field}    init(n: Int) {{
        self.n = n
        self.m = n + 1
{extra_init}    }}
    readonly func get() -> Int {{ return self.n * 100 + self.m }}
{extra}}}
'''


PLAIN = nocopy().replace('object T', 'object R')
METHODS = 'func make(n: Int) -> T { return T(n) }\nfunc read(t: T) -> Int { return t.get() }\n'
KINDS = {
    'plain': nocopy() + METHODS,
    'holds': PLAIN + '''nocopy object T {
    var a: Int
    var r: R
    init(n: Int) {
        self.a = 5
        self.r = R(n)
    }
    readonly func get() -> Int { return self.r.get() }
}
''' + METHODS,
    'drops': nocopy(extra='    drop { ended += 1 }\n') + METHODS,
    'text': nocopy('    var s: String\n', '        self.s = "text {n}"\n') + METHODS,
    'list': nocopy('    var xs: [Int]\n', '        self.xs = [n, n]\n') + METHODS,
    'optional': PLAIN + '''func make(n: Int) -> R? { return R(n) }
func read(t: R?) -> Int {
    if t != null { return t.get() }
    return -1
}
''',
    'enum': PLAIN + '''enum E {
    Empty,
    Full(R),
}
func make(n: Int) -> E { return E.Full(R(n)) }
func read(t: E) -> Int {
    match t {
        E.Full(r) -> { return r.get() }
        E.Empty -> { return -1 }
    }
}
''',
    'iface': '''interface I {
    readonly func get() -> Int
}
object A impl I {
    var n: Int
    var m: Int
    init(n: Int) {
        self.n = n
        self.m = n + 1
    }
    readonly func get() -> Int { return self.n * 100 + self.m }
}
object B impl I {
    var s: String
    init() { self.s = "b" }
    readonly func get() -> Int { return self.s.len() }
}
func make(n: Int) -> I {
    if n < 0 { return B() }
    return A(n)
}
func read(t: I) -> Int { return t.get() }
''',
}
TYPE = {'optional': 'R?', 'enum': 'E', 'iface': 'I'}
HAS_METHOD = ('plain', 'holds', 'drops', 'text', 'list', 'iface')

# name: (statements, numbers that must be printed)
WAYS = {
    'val': ('var r = make(7)\nval z = r.take()\nr = make(1)\nsay(read(z))\nsay(read(r))', [7, 1]),
    'var': ('var r = make(7)\nvar z = r.take()\nr = make(1)\nsay(read(z))\nz = make(2)\nsay(read(z))\nsay(read(r))',
            [7, 2, 1]),
    'no_assign': ('var r = make(7)\nval z = r.take()\nsay(read(z))', [7]),
    'direct': ('var r = make(7)\nsay(read(r.take()))\nr = make(1)\nsay(read(r))', [7, 1]),
    'two': ('var r = make(7)\nvar q = make(8)\nval z = r.take()\nr = make(1)\nsay(both(z, q.take()))', [78]),
    'chain': ('var r = make(7)\nvar y = r.take()\nr = make(1)\nval z = y.take()\ny = make(2)\nsay(read(z))\n'
              'say(read(y))\nsay(read(r))', [7, 2, 1]),
    'exchange': ('var a = make(1)\nvar b = make(2)\nvar t = a.take()\na = b.take()\nb = t.take()\nsay(read(a))\n'
                 'say(read(b))', [2, 1]),
    'branch': ('var r = make(7)\nval z = r.take()\nif many > 3 { r = make(1) } else { r = make(2) }\nsay(read(z))\n'
               'say(read(r))', [7, 1]),
    'loop': ('var r = make(3)\nfor i in range(3) {\n    val z = r.take()\n    r = make(i + 4)\n    say(read(z))\n}\n'
             'say(read(r))', [3, 4, 5, 6]),
    'outlives': ('var r = make(3)\nvar last = make(1)\nfor i in range(3) {\n    say(read(last))\n    last = r.take()\n'
                 '    r = make(i + 4)\n}\nsay(read(last))', [1, 3, 4, 5]),
    'funcvalue': ('var r = make(7)\nval f = read\nval z = r.take()\nr = make(1)\nsay(f(z))', [7]),
    'task': ('var r = make(7)\nval z = r.take()\nr = make(1)\nval h = spawn("t") { say(read(z)) }\nawait h', [7]),
    'returned': ('val z = moved()\nsay(read(z))', [7]),
    'pushed': ('var r = make(7)\nvar xs: [TYPE] = []\nxs.push(r.take())\nr = make(1)\nsay(read(xs[0]))', [7]),
    'field': ('var r = make(7)\nvar k = Keep()\nk.t = r.take()\nr = make(1)\nsay(read(k.t))', [7]),
    'method': ('var r = make(7)\nval z = r.take()\nr = make(1)\nsay(z.get())', [7]),
    'method_direct': ('var r = make(7)\nsay(r.take().get())', [7]),
}
NEEDS_METHOD = ('method', 'method_direct')


def ways(kind):
    return [w for w in WAYS if w not in NEEDS_METHOD or kind in HAS_METHOD]


def program(kind):
    t = TYPE.get(kind, 'T')
    out = f'''var ended = 0
var many = 5
{KINDS[kind]}nocopy object Keep {{
    var t: {t}
    init() {{ self.t = make(0) }}
}}
func say(n: Int) {{ println("{{n}}") }}
func both(a: {t}, b: {t}) -> Int {{ return read(a) * 10000 + read(b) }}
func moved() -> {t} {{
    var r = make(7)
    var z = r.take()
    r = make(1)
    return z.take()
}}
'''
    for w in ways(kind):
        body = WAYS[w][0].replace('TYPE', t).replace('\n', '\n    ')
        out += f'func way_{w}() {{\n    println("{w}")\n    {body}\n}}\n'
    return out + 'func main() {\n' + ''.join(f'    way_{w}()\n' for w in ways(kind)) + '}\n'


def want(kind):
    out = []
    for w in ways(kind):
        out.append(w)
        for n in WAYS[w][1]:
            value = lambda k: k * 100 + k + 1
            out.append(str(value(7) * 10000 + value(8) if n == 78 else value(n)))
    return out


def run_one(ironc, work, kind, flags):
    tag = kind + ''.join(flags).replace('-', '_').replace('=', '_')
    src, exe = os.path.join(work, tag + '.iron'), os.path.join(work, tag + '.bin')
    with open(src, 'w') as f:
        f.write(program(kind))
    p = subprocess.run([ironc, 'build', src, '-o', exe] + flags, capture_output=True, text=True, timeout=900, cwd=work)
    if p.returncode != 0:
        return tag, 'does not build: ' + (p.stdout + p.stderr)[:1500]
    p = subprocess.run([exe], capture_output=True, text=True, timeout=900, cwd=work)
    os.remove(exe)
    got = p.stdout.split()
    if p.returncode == 0 and got == want(kind):
        return tag, ''
    way, wrong = '', []
    for g, e in zip(got, want(kind)):
        if not e.isdigit():
            way = e
        if g != e:
            wrong.append(f'{way}: {g} for {e}')
    return tag, f'rc={p.returncode} {"; ".join(wrong)} {p.stderr[-300:]}'


def main():
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    os.makedirs(work, exist_ok=True)
    modes = ([], ['--borrow-check=off'], ['--borrow-check=strict'], ['--no-optimize'])
    cells = [(k, m) for k in KINDS for m in modes]
    failed = 0
    with ThreadPoolExecutor(jobs) as pool:
        for tag, problem in pool.map(lambda c: run_one(ironc, work, *c), cells):
            if problem:
                failed += 1
                print(f'FAIL {tag}: {problem}')
    print(f'taken_value_matrix {"FAILED " + str(failed) if failed else "OK"}: {len(cells)} programs, '
          f'{sum(len(ways(k)) for k in KINDS)} uses in each mode')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
