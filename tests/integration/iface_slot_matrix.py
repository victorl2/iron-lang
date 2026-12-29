#!/usr/bin/env python3
"""An implementor written into a place of interface type is converted to the
interface value, whatever the place is and wherever the object comes from
(#2046, #2047, #2358).

A cell is one program: `check` accepts it, it builds, prints the area of the
object and (--valgrind) neither leaks nor reads freed memory.

  slot    the place: a `val`, a `var`, an assignment, a global, a result, a field
          (of a local, in init, of a variable a lambda captures, of a heap
          object it captures, of an element of a `layout: soa` list), a
          captured variable, an argument, an optional, an element, a
          component of a tuple, a payload; see SLOTS
  value   the object: fresh (made in place), local, param, varparam (a `var`
          parameter), heap (a heap binding), field (of a parameter), elem
          (of a list), captured (by the lambda the code is in), self (the
          receiver of a method)
  kind    plain (a number, copied as its bytes), small (with a String), or
          big (kept in a cell of its own by the interface's union)

Usage: iface_slot_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--stride N]
       [--keep DIR] [--valgrind]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = '''interface Shape {
    readonly func area() -> Int
}
object Sq impl Shape {
    val n: Int
    val s: String
    init(n: Int) {
        self.n = n
        self.s = "square {n}, long enough for the heap"
    }
    readonly func area() -> Int { return self.n * self.n }
}
object Big impl Shape {
    val n: Int
    val a: Int
    val b: Int
    val c: Int
    val d: Int
    val e: Int
    val f: Int
    val g: Int
    val h: Int
    val i: Int
    val s: String
    init(n: Int) {
        self.n = n
        self.a = 1
        self.b = 1
        self.c = 1
        self.d = 1
        self.e = 1
        self.f = 1
        self.g = 1
        self.h = 1
        self.i = 1
        self.s = "big {n}, long enough for the heap"
    }
    readonly func area() -> Int { return self.n * self.n * self.a }
}
object Plain impl Shape {
    val n: Int
    init(n: Int) { self.n = n }
    readonly func area() -> Int { return self.n * self.n }
}
object Dot impl Shape {
    readonly func area() -> Int { return 0 }
}
object Holder {
    var k: Int
    var sh: Shape
    init(k: Int) {
        self.k = k
        self.sh = Dot()
    }
}
object Given {
    var sh: Shape
    init(v: {T}) { self.sh = v }
}
object Row {
    var k: Int
    var sh: Shape
    init(k: Int) {
        self.k = k
        self.sh = {T}(k)
    }
}
enum Pay { Nil, Has(Shape) }
object Pair { val q: {T} }
var glob: Shape = Dot()
func show(s: Shape) { println("{s.area()}") }
func size(s: Shape) -> Int { return s.area() }
func run(f: func() -> Void) { f() }
'''

# What is done with the value V, printing its area.
SLOTS = {
    'bind': 'val t: Shape = {V}\n    show(t)',
    'bindvar': 'var t: Shape = {V}\n    show(t)\n    t = Dot()',
    'assign': 'var t: Shape = Dot()\n    t = {V}\n    show(t)',
    'global': 'glob = {V}\n    show(glob)',
    'return': None,
    'lambdaret': None,
    'field': 'var h = Holder(1)\n    h.sh = {V}\n    show(h.sh)',
    'fieldinit': 'val h = Given({V})\n    show(h.sh)',
    'fieldheap': 'var h = heap Holder(1)\n    h.sh = {V}\n    show(h.sh)\n    free h',
    'fieldshared': 'val h = shared Holder(1)\n    h.sh = {V}\n    show(h.sh)',
    'fieldcap': 'var h = Holder(1)\n    run(func() { h.sh = {V} })\n    show(h.sh)',
    'fieldcapheap': 'var h = heap Holder(1)\n    run(func() { h.sh = {V} })\n    show(h.sh)\n    free h',
    'fieldsoa': 'var hs: [Holder, layout: soa] = [Holder(1), Holder(2)]\n    hs[1].sh = {V}\n'
                '    println("{hs[1].sh.area()}")',
    'varcap': 'var t: Shape = Dot()\n    run(func() { t = {V} })\n    show(t)',
    'arg': 'show({V})',
    'argpure': 'val r = size({V}) + 1\n    println("{r - 1}")',
    'opt': 'val t: Shape? = {V}\n    if t != null { show(t) }',
    'optvar': 'var t: Shape? = {V}\n    if t != null { show(t) }\n    t = null',
    'listlit': 'val t: [Shape] = [{V}]\n    println("{t[0].area()}")',
    'listpush': 'var t: [Shape] = []\n    t.push({V})\n    println("{t[0].area()}")',
    'listset': 'var t: [Shape] = [Dot()]\n    t[0] = {V}\n    println("{t[0].area()}")',
    'vec': 'var t: [Shape; 2] = [Dot(), Dot()]\n    t[1] = {V}\n    println("{t[1].area()}")',
    'map': 'var t = Map[Int, Shape]()\n    t.put(1, {V})\n    println("{t.get(1).area()}")',
    'tuple': 'val (a, b) = ({V}, 5)\n    show(a)',
    'payload': 'val t = Pay.Has({V})\n    match t {\n        Pay.Has(s) -> { println("{s.area()}") }\n'
               '        else -> {}\n    }',
}
VALUES = ('fresh', 'local', 'param', 'varparam', 'heap', 'field', 'elem', 'captured', 'self')
KINDS = {'plain': 'Plain', 'small': 'Sq', 'big': 'Big'}

# A `layout: soa` row built by its own init (#2046, the programs of #2358 and
# of the comment about #2876).
EXTRA = {
    'soa-push': ('9\n', PRELUDE + '''func main() {
    var hs: [Row, layout: soa] = []
    hs.push(Row(3))
    println("{hs[0].sh.area()}")
}
'''),
    'soa-literal': ('9\n', PRELUDE + '''func main() {
    var hs: [Row, layout: soa] = [Row(2), Row(3)]
    println("{hs[1].sh.area()}")
}
'''),
    # An implementor that holds a nocopy object, given to a captured field.
    'nocopy-in-lambda': ('before\ncallee <tcp 1>\nafter <tcp 9>\nend\n', '''interface Link {
    readonly func state() -> String
    func close()
}
object Udp impl Link {
    var n: Int
    init() { self.n = 0 }
    readonly func state() -> String { return "udp {self.n}" }
    func close() { self.n = self.n + 1 }
}
nocopy object Conn {
    var name: String
    init(i: Int) { self.name = "tcp {i}" }
}
object Tcp impl Link {
    var c: Conn
    init(i: Int) { self.c = Conn(i) }
    readonly func state() -> String { return self.c.name }
    func close() { self.c.name = "closed {self.c.name}" }
}
func noop() { }
func run(f: func() -> Void) { f() }
func use(l: Link, f: func() -> Void) -> String {
    f()
    return l.state()
}
object Own {
    var l: Link
    init() { self.l = Tcp(1) }
}
func way(var l: Link, f: func() -> Void) -> String { return use(l, f) }
func main() {
    var o = Own()
    println("before")
    val got = way(o.l, func() { o.l = Tcp(9) })
    println("callee <{got}>")
    println("after <{o.l.state()}>")
    println("end")
}
'''),
    'method-in-lambda': ('9\n', PRELUDE + '''object Desk {
    var sh: Shape
    init() { self.sh = Dot() }
    func renew() { self.sh = {T}(3) }
}
func main() {
    var d = Desk()
    run(func() { d.renew() })
    show(d.sh)
}
'''),
}


def program(slot, value, kind):
    if (slot, value, kind) == ('tuple', 'self', 'plain'):
        return None             # `self` as a component does not build (#3356)
    t = KINDS[kind]
    v, pre, post = {
        'fresh': ('{T}(3)', '', ''),
        'local': ('q', 'val q = {T}(3)\n    ', ''),
        'param': ('q', '', ''),
        'varparam': ('q', '', ''),
        'heap': ('q', 'val q = heap {T}(3)\n    ', '\n    free q'),
        'field': ('p.q', '', ''),
        'elem': ('xs[0]', '', ''),
        'captured': ('q', '', ''),
        'self': ('self', '', ''),
    }[value]
    head, call = {
        'param': ('func work(q: {T}){R}', 'work({T}(3))'),
        'varparam': ('func work(var q: {T}){R}', 'work(w)'),
        'field': ('func work(p: Pair){R}', 'work(Pair({T}(3)))'),
        'elem': ('func work(xs: [{T}]){R}', 'work([{T}(3)])'),
        'self': ('func {T}.work(){R}', 'w.work()'),
    }.get(value, ('func work(){R}', 'work()'))
    body = SLOTS[slot]
    ret = ''
    if slot == 'return':
        if value == 'heap':
            return None         # the binding cannot be freed after the return
        ret, body = ' -> Shape', 'return {V}'
    elif slot == 'lambdaret':
        if value == 'elem':
            return None         # a lambda does not capture a list it borrows
        body = 'val f = func() -> Shape { return {V} }\n    val t = f()\n    show(t)'
    body = pre + body + post
    if value == 'captured':
        if slot in ('return', 'lambdaret'):
            return None
        body = 'val q = {T}(3)\n    run(func() {\n    ' + body + '\n    })'
    if value == 'varparam' and 'func()' in body:
        return None             # a lambda that captures a var parameter is refused
    src = PRELUDE + head + ' {\n    ' + body + '\n}\nfunc main() {\n'
    if value in ('varparam', 'self'):
        src += '    var w = {T}(3)\n'
    if slot == 'return':
        src += '    val t = ' + call + '\n    show(t)\n'
    else:
        src += '    ' + call + '\n'
    if value == 'varparam':
        src += '    println("{w.area()}")\n'
    src += '}\n'
    if value == 'self':
        # a method of the object, written in it
        i = src.index('func {T}.work()')
        j = src.index('func main()')
        method = src[i:j].replace('{T}.', '')
        src = src[:i] + 'patch object {T} {\n    ' + method.replace('\n', '\n    ').rstrip() + '\n}\n' + src[j:]
    return src.replace('{V}', v).replace('{R}', ret).replace('{T}', t)


def run_cell(args, cell, out):
    name = '-'.join(cell)
    if cell[0] == 'extra':
        want, src = EXTRA[cell[1]]
        src = src.replace('{T}', KINDS[cell[2]])
    else:
        src = program(*cell)
        want = '9\n9\n' if cell[1] == 'varparam' else '9\n'
    path = os.path.join(out, name + '.iron')
    exe = os.path.join(out, name + '.exe')
    with open(path, 'w') as f:
        f.write(src)
    # (this one changes the field while a call is lent it: E0377, and what the
    # callee then reads is what the cell shows)
    mode = ['--borrow-check=off'] if cell[:2] == ('extra', 'nocopy-in-lambda') else []
    r = subprocess.run([args.ironc, 'build', *mode, path, '-o', exe], capture_output=True, text=True,
                       errors='replace', cwd=out)
    if r.returncode != 0:
        text = re.sub(r'\x1b\[[0-9;]*m', '', r.stdout + r.stderr)
        errs = [x for x in text.splitlines() if 'error' in x] or ['no message']
        kind = 'C' if 'clang exited' in text else 'refused'
        return name, '%s: %s' % (kind, errs[0].strip()[:200])
    cmd = [exe]
    if args.valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=99', '--leak-check=full',
               '--errors-for-leak-kinds=definite,indirect', exe]
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    os.unlink(exe)
    if r.returncode != 0 or r.stdout != want:
        err = ' '.join(re.sub(r'==\d+==', '', r.stderr).split())
        return name, 'run: exit %d, %r %s' % (r.returncode, r.stdout[:80], err[:200])
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', '-j', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--keep')
    ap.add_argument('--valgrind', action='store_true')
    args = ap.parse_args()
    args.ironc = os.path.abspath(args.ironc)
    cells = [('extra', x, k) for x in EXTRA for k in KINDS]
    cells += [(s, v, k) for s in SLOTS for v in VALUES for k in KINDS if program(s, v, k)]
    cells = [c for c in cells if args.only in '-'.join(c)][::args.stride]
    tmp = None
    out = args.keep
    if out:
        os.makedirs(out, exist_ok=True)
        out = os.path.abspath(out)
    else:
        tmp = tempfile.TemporaryDirectory()
        out = tmp.name
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for name, why in pool.map(lambda c: run_cell(args, c, out), cells):
            if why:
                failed += 1
                print('FAIL %s: %s' % (name, why), flush=True)
    if tmp:
        tmp.cleanup()
    if failed or not cells:
        print('iface_slot_matrix: %d of %d programs failed' % (failed, len(cells)))
        return 1
    print('iface_slot_matrix OK: %d programs' % len(cells))
    return 0


if __name__ == '__main__':
    sys.exit(main())
