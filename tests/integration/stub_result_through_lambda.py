#!/usr/bin/env python3
"""A pointer that a library function returns by way of a lambda (#4122).

`via(p, q)` returns `p` in each function of MUST, through a lambda that
captured it, was given it, or stored it in a variable it captured. A program
gives the result to a function that makes the list `p` points into grow, and
then reads it: E0377, against the stub of the library as with its source.
The stub said nothing of `p` before, and the program was accepted.

Each function of NEAR has the same lambda and returns `q` alone. Its stub must
not say `p>result`, and the program must be accepted against it. (With the
source in the program, the rule goes by the types and refuses these.)

DANGLES and READS are whole programs: what a lambda gives is what its
`return`s hold, no less and no more.

Usage: stub_result_through_lambda.py BUILD_DIR [-j N]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIB = '''pub object Holder {
    pub var note: String
    pub var n: Int
    pub init(i: Int) {
        self.n = i
        self.note = "name number {i} long enough for the heap"
    }
    pub readonly func text() -> String { return self.note }
}
pub object Cb { val get: func() -> *Holder }
pub object Cb2 { val go: func() -> Void }
pub func same(f: func() -> Void) -> func() -> Void { return f }
pub interface Src { func at() -> *Holder }
pub object PS impl Src {
    val p: *Holder
    pub func at() -> *Holder { return self.p }
}
pub object Pair { val a: *Holder
    val n: Int }
pub var xs: [Holder] = [Holder(1), Holder(2)]
pub func chg() { for i in range(40) { xs.push(Holder(i)) } }
pub func use(p: *Holder) {
    chg()
    println(p.text())
}
pub func run(f: func() -> Void) { f() }
pub func call(f: func() -> *Holder) -> *Holder { return f() }
pub func call1(f: func(*Holder) -> *Holder, p: *Holder) -> *Holder { return f(p) }
pub func give(p: *Holder) -> func() -> *Holder { return func() -> *Holder { return p } }
pub func feed(f: func(*Holder) -> *Holder, a: *Holder, b: *Holder) -> *Holder {
    f(a)
    return f(b)
}
pub func put(var a: *Holder, b: *Holder) { a = b }
pub func less(a: *Holder, b: *Holder) -> Bool { return a.n < b.n }
pub func direct(p: *Holder) -> *Holder { return p }
'''

MUST = {
    'direct': '''return p''',
    'lambda': '''val f = func() -> *Holder { return p }
    return f()''',
    'lambda_val': '''val f = func() -> *Holder { return p }
    val r = f()
    return r''',
    'lambda_local': '''val f = func() -> *Holder {
        val z = p
        return z
    }
    return f()''',
    'lambda_var': '''var f = func() -> *Holder { return q }
    f = func() -> *Holder { return p }
    return f()''',
    'copyval': '''val z = p
    val f = func() -> *Holder { return z }
    return f()''',
    'alias': '''val f = func() -> *Holder { return p }
    val g = f
    return g()''',
    'nested': '''val f = func() -> *Holder { return p }
    val g = func() -> *Holder { return f() }
    return g()''',
    'deep': '''val f = func() -> *Holder {
        val g = func() -> *Holder { return p }
        return g()
    }
    return f()''',
    'list': '''val fs = [func() -> *Holder { return p }]
    return fs[0]()''',
    'field': '''val c = Cb(func() -> *Holder { return p })
    return c.get()''',
    'field_shared': '''val c = shared Cb(func() -> *Holder { return p })
    return c.get()''',
    'given': '''return call(func() -> *Holder { return p })''',
    'given_val': '''val f = func() -> *Holder { return p }
    return call(f)''',
    'made': '''return give(p)()''',
    'made_val': '''val f = give(p)
    return f()''',
    'arg': '''val f = func(h: *Holder) -> *Holder { return h }
    return f(p)''',
    'arg_call': '''return call1(func(h: *Holder) -> *Holder { return h }, p)''',
    'named': '''val f = direct
    return f(p)''',
    'iface': '''var s: Src = PS(p)
    return s.at()''',
    'via_callee': '''val f = func() -> *Holder { return direct(p) }
    return f()''',
    'pair_in': '''val z = Pair(p, 1)
    val f = func() -> *Holder { return z.a }
    return f()''',
    'pair_out': '''val f = func() -> Pair { return Pair(p, 1) }
    return f().a''',
    'tuple_out': '''val f = func() -> (*Holder, Int) { return (p, 1) }
    val (a, _) = f()
    return a''',
    'fn_out': '''val f = func() -> func() -> *Holder { return func() -> *Holder { return p } }
    return f()()''',
    'if': '''val f = func() -> *Holder {
        if q.n > 3 { return p }
        return q
    }
    return f()''',
    'match': '''val f = func() -> *Holder { return p }
    match q.n {
        0 -> { return q }
        else -> { return f() }
    }''',
    'cell': '''var z = q
    val f = func() -> *Holder {
        z = p
        return z
    }
    return f()''',
    'cell_out': '''var z = q
    val f = func() -> Int {
        z = p
        return 1
    }
    if f() > 0 { return z }
    return q''',
    'cell_arg': '''var z = q
    run(func() { z = p })
    return z''',
    'param_var': '''var z = p
    val f = func() -> *Holder { return z }
    return f()''',
    'cell_void': '''var z = q
    val f = func() {
        z = p
    }
    f()
    return z''',
    'cell_void_twice': '''var z = q
    val f = func() {
        z = p
    }
    z = q
    f()
    return z''',
    'cell_alias': '''var z = q
    val f = func() {
        z = p
    }
    val g = f
    g()
    return z''',
    'cell_given': '''var z = q
    val f = func() {
        z = p
    }
    run(f)
    return z''',
    'cell_nested': '''var z = q
    val f = func() {
        z = p
    }
    val g = func() { f() }
    g()
    return z''',
    'cell_param': '''var z = q
    val f = func(h: *Holder) { z = h }
    f(p)
    return z''',
    'cell_field': '''var z = q
    val c = Cb2(func() { z = p })
    c.go()
    return z''',
    'cell_listed': '''var z = q
    val fs = [func() { z = p }]
    fs[0]()
    return z''',
    'cell_var': '''var z = q
    var f = func() { println(q.note) }
    f = func() { z = p }
    f()
    return z''',
    'cell_made': '''var z = q
    val f = same(func() { z = p })
    f()
    return z''',
    'cell_loop': '''var z = q
    val f = func() { z = p }
    var r = q
    for i in range(3) {
        r = z
        f()
    }
    return r''',
    'cell_if': '''var z = q
    if q.n > 3 {
        val f = func() { z = p }
        f()
    }
    return z''',
    'later_nested': '''var z = q
    val f = func() -> *Holder { return z }
    val g = func() -> *Holder { return f() }
    z = p
    return g()''',
    'later_local': '''var z = q
    val f = func() -> *Holder {
        var o = z
        return o
    }
    z = p
    return f()''',
    'later_other': '''var z = q
    var n = q
    val f = func() -> *Holder {
        n = q
        return z
    }
    z = p
    return f()''',
    'later_alias': '''var z = q
    val f = func() -> *Holder { return z }
    val g = f
    z = p
    return g()''',
    'later_var': '''var z = q
    var f = func() -> *Holder { return q }
    f = func() -> *Holder { return z }
    z = p
    return f()''',
    'later_field': '''var z = q
    val c = Cb(func() -> *Holder { return z })
    z = p
    return c.get()''',
    'later_list': '''var z = q
    val fs = [func() -> *Holder { return z }]
    z = p
    return fs[0]()''',
    'later_given': '''var z = q
    val f = func() -> *Holder { return z }
    z = p
    return call(f)''',
    'later_made': '''var z = q
    val f = func() -> func() -> *Holder {
        return func() -> *Holder { return z }
    }
    z = p
    return f()()''',
    'fed': '''var z = q
    return feed(func(h: *Holder) -> *Holder {
        val r = z
        z = h
        return r
    }, p, q)''',
    'fed_val': '''var z = q
    val f = func(h: *Holder) -> *Holder {
        val r = z
        z = h
        return r
    }
    return feed(f, p, q)''',
    'assigned_local': '''val f = func() -> *Holder {
        var b = q
        if q.n > 3 { b = p }
        return b
    }
    return f()''',
    'assigned_by_call': '''val f = func() -> *Holder {
        var b = q
        put(b, p)
        return b
    }
    return f()''',
    'called_stores': '''var z = q
    val s = func() -> Int {
        z = p
        return 1
    }
    val f = func() -> *Holder {
        if s() > 0 { return z }
        return q
    }
    return f()''',
}

NEAR = {
    'less': '''val f = func() -> *Holder {
        if less(p, q) { return q }
        return q
    }
    return f()''',
    'called': '''val s = func() -> Int { return p.n }
    val f = func() -> *Holder {
        if s() > 3 { return q }
        return q
    }
    return f()''',
    'local_var': '''val f = func() -> *Holder {
        var b = q
        if p.n > 3 { b = q }
        return b
    }
    return f()''',
    'listed': '''val fs = [func() -> *Holder {
        println(p.note)
        return q
    }]
    return fs[0]()''',
    'other': '''val f = func() -> *Holder {
        println(p.note)
        return q
    }
    return f()''',
    'global': '''val f = func() -> *Holder {
        println(p.note)
        return q
    }
    return f()''',
    'unused': '''val f = func() -> Int { return p.n }
    if f() > 0 { return q }
    return q''',
    'q': '''val f = func() -> *Holder { return q }
    return f()''',
    'given': '''return call(func() -> *Holder {
        println(p.note)
        return q
    })''',
    'given_val': '''val f = func() -> *Holder {
        val z = q
        println(p.note)
        return z
    }
    return call(f)''',
    'arg': '''val f = func(h: *Holder) -> *Holder {
        println(p.note)
        return h
    }
    return f(q)''',
    'cell_uncalled': '''var z = q
    val f = func() { z = p }
    if q.n > 100 { return q }
    return q''',
    'cell_reset': '''var z = q
    val f = func() { z = p }
    f()
    z = q
    return z''',
    'direct': '''println(p.note)
    return q''',
}

# The same in one program, checker on: a pointer to a local of `t` that the
# lambda returns, or puts in what it returns, is E0376, and a number the
# lambda reads through that pointer is not.
WHOLE = '''object H {
    var n: Int
    init(n: Int) { self.n = n }
}
object Pt { val x: Int }
interface Sh { readonly func a() -> Int }
object C impl Sh {
    val r: Int
    readonly func a() -> Int { return self.r }
}
object Op { val f: func(Int) -> H }
func direct(p: *H) -> *H { return p }
func less(a: *H, b: *H) -> Bool { return a.n < b.n }
func log(a: *H, b: *H) { println("{a.n} {b.n}") }
func app(f: func() -> *H) -> *H { return f() }
func mk(k: Int) -> func(Int) -> H { return func(i: Int) -> H { return H(i + k) } }
var glob: [Sh] = []
func appi(f: func() -> Sh) -> Sh { return f() }
func appf(f: func() -> func() -> Int) -> func() -> Int { return f() }
func appr(f: func() -> Result[Int, String]) -> Result[Int, String] { return f() }
'''

DANGLES = {
    'val': '''func t() -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H { return r }
    return f()
}
func main() { println("{t().n}") }
''',
    'iface': '''object Q impl Sh {
    val h: *H
    readonly func a() -> Int { return self.h.n }
}
func t() -> Sh {
    val l = H(3)
    val r = direct(l)
    val f = func() -> Sh { return Q(r) }
    return f()
}
func main() { println("{t().a()}") }
''',
    'fn': '''func t() -> func() -> Int {
    val l = H(3)
    val r = direct(l)
    val f = func() -> func() -> Int { return func() -> Int { return r.n } }
    return f()
}
func main() { println("{t()()}") }
''',
    'cell': '''func t(p: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    var z = p
    val f = func() -> *H {
        z = r
        return z
    }
    return f()
}
func main() { 
    val h = H(1)
    println("{t(h).n}")
 }
''',
    'list': '''func t(p: *H) -> [*H] {
    val l = H(3)
    val r = direct(l)
    val f = func() -> [*H] {
        var o: [*H] = [p]
        o.push(r)
        return o
    }
    return f()
}
func main() { 
    val h = H(1)
    println("{t(h)[1].n}")
 }
''',
    'app': '''func t() -> *H {
    val l = H(3)
    val r = direct(l)
    return app(func() -> *H { return r })
}
func main() { println("{t().n}") }
''',
    'assigned': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        var b = p
        if q.n > 0 { b = r }
        return b
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'less': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        if less(p, r) { return r }
        return q
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
}

READS = {
    'less': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        if less(p, r) { return p }
        return q
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'less_app': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    return app(func() -> *H {
        if less(p, r) { return p }
        return q
    })
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'log': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        log(p, r)
        return p
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'called': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val s = func() -> Int { return r.n }
    val f = func() -> *H {
        if s() > 3 { return p }
        return q
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'local_var': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        var b = p
        if q.n > r.n { b = q }
        return b
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'other_var': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    var n = q
    val f = func() -> *H {
        n = q
        println("{r.n}")
        return p
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'field': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val o = Op(func(i: Int) -> H { return H(r.n + i) })
    val f = func() -> *H {
        val k = o.f(1)
        println("{k.n}")
        return p
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'var': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    var f = func() -> *H {
        println("{r.n}")
        return p
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'listed': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val fs = [func() -> *H {
        println("{r.n}")
        return p
    }]
    return fs[0]()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'other': '''func t(p: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        println("{r.n}")
        return p
    }
    return f()
}
func main() {
    val h = H(1)
    println("{t(h).n}")
}
''',
    'other_app': '''func t(p: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    return app(func() -> *H {
        println("{r.n}")
        return p
    })
}
func main() {
    val h = H(1)
    println("{t(h).n}")
}
''',
    'obj': '''func t() -> H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> H { return H(r.n) }
    return f()
}
func main() { println("{t().n}") }
''',
    'iface': '''func t() -> Sh {
    val l = H(3)
    val r = direct(l)
    val f = func() -> Sh { return C(r.n) }
    return f()
}
func main() { println("{t().a()}") }
''',
    'iface_glob': '''func t() {
    val l = H(3)
    val r = direct(l)
    val f = func() -> Sh { return C(r.n) }
    glob.push(f())
}
func main() {
    t()
    println("{glob[0].a()}")
}
''',
    'fn': '''func t() -> func() -> Int {
    val l = H(3)
    val r = direct(l)
    val f = func() -> func() -> Int {
        val k = r.n
        return func() -> Int { return k }
    }
    return f()
}
func main() { println("{t()()}") }
''',
    'list': '''func t() -> [Sh] {
    val l = H(3)
    val r = direct(l)
    val f = func() -> [Sh] { return [C(r.n)] }
    return f()
}
func main() { println("{t()[0].a()}") }
''',
    'cond': '''func t(p: *H, q: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    val f = func() -> *H {
        if r.n > 2 { return p }
        return q
    }
    return f()
}
func main() {
    val h = H(1)
    val g = H(2)
    println("{t(h, g).n}")
}
''',
    'mk': '''func main() {
    val f = mk(2)
    var xs = [f(1)]
    xs.push(f(3))
    println("{xs[1].n}")
}
''',
    'enum': '''func t() -> Result[Int, String] {
    val l = H(3)
    val r = direct(l)
    val f = func() -> Result[Int, String] { return Result.Ok(r.n) }
    return f()
}
func main() {
    match t() {
        Result.Ok(v) -> { println("{v}") }
        Result.Err(e) -> { println(e) }
    }
}
''',
    'opfield': '''func t() -> H {
    val l = H(3)
    val r = direct(l)
    val o = Op(func(i: Int) -> H { return H(r.n + i) })
    return o.f(2)
}
func main() { println("{t().n}") }
''',
    'iface_app': '''func t() -> Sh {
    val l = H(3)
    val r = direct(l)
    return appi(func() -> Sh { return C(r.n) })
}
func main() { println("{t().a()}") }
''',
    'enum_app': '''func t() -> Result[Int, String] {
    val l = H(3)
    val r = direct(l)
    return appr(func() -> Result[Int, String] { return Result.Ok(r.n) })
}
func main() {
    match t() {
        Result.Ok(v) -> { println("{v}") }
        Result.Err(e) -> { println(e) }
    }
}
''',
    'count': '''func t(p: *H) -> *H {
    val l = H(3)
    val r = direct(l)
    var n = 0
    val f = func() -> *H {
        n = n + r.n
        n += 1
        return p
    }
    return f()
}
func main() { 
    val h = H(1)
    println("{t(h).n}")
 }
''',
}

# Refused against the stub too, before #4122 as well: a function given by the
# name of a `val`, or called out of a list, counts as one that may return anything (E0377), and a
# pointer given to a lambda as one that escapes (E0378, checker on).
KNOWN = {'listed': {'off': {'E0377'}, 'on': {'E0377'}}, 'given_val': {'off': {'E0377'}, 'on': {'E0377'}}, 'arg': {'on': {'E0378'}}}

APP = '''func main() {
    val h = Holder(9)
    val v = xs.view()
    use(via(v[0], h))
}
'''


def main():
    build = os.path.abspath(sys.argv[1])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    env = dict(os.environ, PATH=build + os.pathsep + os.environ['PATH'], IRON_OFFLINE='1')

    def run(cmd, cwd):
        p = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, errors='replace', timeout=100)
        return p.returncode, p.stdout

    def codes(cmd, cwd):
        rc, out = run(cmd, cwd)
        found = set(re.findall(r'error\[(E\d+)\]', out))
        return found if (rc != 0) == bool(found) else {f'exit {rc}: {out[-300:]}'}

    def one(case):
        name, body, must = case
        bad = []
        with tempfile.TemporaryDirectory(prefix='iron-stub-lambda-') as work:
            os.mkdir(os.path.join(work, 'src'))
            lib = LIB + 'pub func via(p: *Holder, q: *Holder) -> *Holder {\n    ' + body + '\n}\n'
            with open(os.path.join(work, 'iron.toml'), 'w') as f:
                f.write('[package]\nname = "lib"\nversion = "0.1.0"\ntype = "lib"\n')
            with open(os.path.join(work, 'src', 'lib.iron'), 'w') as f:
                f.write(lib)
            rc, out = run([os.path.join(build, 'iron'), 'build'], work)
            path = os.path.join(work, 'target', 'lib.iron-stub')
            if rc != 0 or not os.path.exists(path):
                return [f'{name}: the library does not build\n{out}']
            with open(path) as f:
                stub = f.read()
            with open(os.path.join(work, 'packed.iron'), 'w') as f:
                f.write(f'-- @file: "lib.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n{stub}'
                        f'-- @file: "app.iron" @line: 1\n{APP}')
            with open(os.path.join(work, 'whole.iron'), 'w') as f:
                f.write(lib + APP)
            above = re.search(r'(?:^//iron:.*\n)*^pub func via\(', stub, re.M).group(0)
            if not must and re.search(r'\bp>result', above):
                bad.append(f'{name}: the stub says p>result')
            ironc = os.path.join(build, 'ironc')
            for mode in ('off', 'on'):
                flag = '--borrow-check=' + mode
                got = codes([ironc, 'check', flag, '--packed-source', 'packed.iron'], work)
                if must:
                    source = codes([ironc, 'check', flag, 'whole.iron'], work)
                    if 'E0377' not in source or got != source:
                        bad.append(f'{name} [{mode}]: {sorted(got)} against the stub, '
                                   f'{sorted(source)} with the source')
                elif got != KNOWN.get(name, {}).get(mode, set()):
                    bad.append(f'{name} [{mode}]: {sorted(got)} against the stub')
        return bad

    def whole(case):
        name, body, dangles = case
        with tempfile.TemporaryDirectory(prefix='iron-lambda-') as work:
            with open(os.path.join(work, 'a.iron'), 'w') as f:
                f.write(WHOLE + body)
            got = codes([os.path.join(build, 'ironc'), 'check', '--borrow-check=on', 'a.iron'], work)
        return [] if got == ({'E0376'} if dangles else set()) else [f'{name} [whole]: {sorted(got)}']

    programs = [(n, b, True) for n, b in DANGLES.items()] + [(n, b, False) for n, b in READS.items()]
    cases = [(n, b, True) for n, b in MUST.items()] + [(n, b, False) for n, b in NEAR.items()]
    with ThreadPoolExecutor(jobs) as pool:
        bad = [line for lines in pool.map(one, cases) for line in lines]
        bad += [line for lines in pool.map(whole, programs) for line in lines]
    if bad:
        sys.exit('\n'.join(['FAIL', *bad]))
    print(f'stub_result_through_lambda OK ({len(MUST)} functions that return the pointer, '
          f'{len(NEAR)} that do not; {len(programs)} whole programs)')


if __name__ == '__main__':
    main()
