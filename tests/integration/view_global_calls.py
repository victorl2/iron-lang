#!/usr/bin/env python3
"""A call written in the initializer of a global is held to the borrow rules
as the same call in a function is (#2608, #2639).

The programs of #2608 and of its comments, written out: 98, in five groups
(the function given to a function that loops; `peek(xs.view())` and its
variants; the shapes of #2570; the `shared` handles of #2669; the comments
of 2026-12-22). Each has a twin with the global moved to the start of
`main` (the lines between `//@G{` and `//@G}`). For every program:

  - the unchecked mode, `--borrow-check=on` and `--borrow-check=strict` each
    accept the program exactly when they accept its twin: an initializer is
    read as a function body is;
  - with the checker on and strict the program is rejected, unless its name
    is in KNOWN (the twin is rejected and the initializer is not: an open
    issue holds it, and the entry goes when it is closed).

Usage: view_global_calls.py IRONC WORKDIR
"""
import concurrent.futures
import os
import re
import subprocess
import sys

# E0376 in a function, accepted in an initializer, stopped at run time: the
# pointer rules do not read an initializer (#2340, item 3).
KNOWN = {'g5_loan_first': 2340, 'g5_loan_keep': 2340, 'g5_loan_note': 2340}
# The twin is another program without the checker: moved into `main` the
# list becomes a local that the lambda captures (E0328), or the lambda
# comes under the marker of `main`, which an initializer cannot carry
# (#2915).
DEFAULT_DIFFERS = {'g3_lambda_list_element', 'g3_gl_lambda_issue'}
MODES = ['--borrow-check=off', '--borrow-check=on', '--borrow-check=strict']

progs = {}
def add(n, s): progs[n] = s.strip('\n') + '\n'

S = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var xs: [String] = [name(1), name(2)]
func grow() { for i in range(100) { xs.push(name(i)) } }
'''
# ---------------- group 1: the body of the issue
P = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object P {
    var name: String
    init(i: Int) { self.name = name(i) }
}
var g: [P] = [P(1), P(2)]
func gpop() { g.pop() }
func count(v: View[P], f: func() -> Void) -> Int {
    var n = 0
    for s in v {
        f()
        n += s.name.upper().len()
    }
    return n
}
'''
for kw in ['val', 'var']:
    add(f'g1_count_{kw}', P + f'''//@G{{
{kw} gn = count(g.view(), gpop)
//@G}}
func main() {{
    println("{{gn}}")
}}''')
    add(f'g1_method_relay_{kw}', P + f'''object R {{
    var k: Int
    init() {{ self.k = 1 }}
    func relay(v: View[P], f: func() -> Void) -> Int {{ return count(v, f) }}
}}
//@G{{
{kw} gn = R().relay(g.view(), gpop)
//@G}}
func main() {{
    println("{{gn}}")
}}''')
    add(f'g1_method_relay_global_{kw}', P + f'''object R {{
    var k: Int
    init() {{ self.k = 1 }}
    func relay(v: View[P], f: func() -> Void) -> Int {{ return count(v, f) }}
}}
var gr: R = R()
//@G{{
{kw} gn = gr.relay(g.view(), gpop)
//@G}}
func main() {{
    println("{{gn}}")
}}''')
    add(f'g1_init_{kw}', P + f'''object C {{
    var n: Int
    init(v: View[P], f: func() -> Void) {{ self.n = count(v, f) }}
}}
//@G{{
{kw} gc = C(g.view(), gpop)
//@G}}
func main() {{
    println("{{gc.n}}")
}}''')
    add(f'g1_lambda_{kw}', P + f'''//@G{{
{kw} gn = count(g.view(), func() {{ g.pop() }})
//@G}}
func main() {{
    println("{{gn}}")
}}''')
    add(f'g1_lambda_calls_{kw}', P + f'''//@G{{
{kw} gn = count(g.view(), func() {{ gpop() }})
//@G}}
func main() {{
    println("{{gn}}")
}}''')

# ---------------- group 2: peek(xs.view()) and its variants (comment of 2026-12-21 03:25)
def g2(n, helpers, init, typ='Int', extra_main=''):
    for kw in ['var', 'val']:
        add(f'g2_{n}_{kw}', S + helpers + f'''
//@G{{
{kw} z: {typ} = {init}
//@G}}
func main() {{
    println("{{z}}")
}}''')
g2('peek_by_name', '''//iron:borrow
func peek(v: View[String]) -> Int {
    grow()
    return v[0].len()
}''', 'peek(xs.view())')
g2('peek_function_value', '''var fv: func() -> Void = grow
func peek(v: View[String]) -> Int {
    fv()
    return v[0].len()
}''', 'peek(xs.view())')
g2('peek_interface', '''interface Change { func go() -> Void }
object Doer impl Change {
    val k: Int
    func go() -> Void { grow() }
}
var gc: Change = Doer(1)
func peek(v: View[String]) -> Int {
    gc.go()
    return v[0].len()
}''', 'peek(xs.view())')
g2('peek_function_given', '''func peek(v: View[String], f: func() -> Void) -> Int {
    f()
    return v[0].len()
}''', 'peek(xs.view(), grow)')
g2('peek_lambda_given', '''func peek(v: View[String], f: func() -> Void) -> Int {
    f()
    return v[0].len()
}''', 'peek(xs.view(), func() { grow() })')
g2('peek_method_self_h', '''object K {
    var h: func() -> Void
    init(h: func() -> Void) { self.h = h }
    func run(v: View[String]) -> Int {
        self.h()
        return v[0].len()
    }
}
var gk: K = K(grow)''', 'gk.run(xs.view())')
g2('index_direct', '''func gi() -> Int {
    grow()
    return 0
}''', 'xs.view()[gi()].len()')
g2('index_direct_upper', '''func gi() -> Int {
    grow()
    return 0
}''', 'xs.view()[gi()].upper()', typ='String')
g2('bytes_param', '''var text: String = name(5)
func use(b: Bytes) -> Int {
    text = name(3)
    return Int(b[0])
}''', 'use(text.bytes())')
g2('bytes_index_direct', '''var text: String = name(5)
func gi() -> Int {
    text = name(3)
    return 0
}''', 'Int(text.bytes()[gi()])')
g2('drop_block', '''object Guard {
    var n: Int
    init(n: Int) { self.n = n }
    drop { grow() }
}
func peek(v: View[String]) -> Int {
    if true {
        val gd = Guard(1)
        println("{gd.n}")
    }
    return v[0].len()
}''', 'peek(xs.view())')
g2('drop_block_scoped', '''object Guard {
    var n: Int
    init(n: Int) { self.n = n }
    drop { grow() }
}
func scoped() {
    val gd = Guard(1)
    println("{gd.n}")
}
func peek(v: View[String]) -> Int {
    scoped()
    return v[0].len()
}''', 'peek(xs.view())')
g2('peek_slice', '''func peek(v: View[String]) -> Int {
    grow()
    return v[0].len()
}''', 'peek(xs.view().slice(0, 1))')
g2('peek_replaced', '''func peek(v: View[String]) -> Int {
    xs = [name(7)]
    return v[0].len()
}''', 'peek(xs.view())')

# ---------------- group 3: the shapes of #2570 (comment of 12:10)
H = S + '''func apply(f: func() -> Void) -> Int {
    val v = xs.view()
    f()
    println(v[0].upper())
    return 1
}
func hand(g: func() -> Void) -> Int { return apply(g) }
object K {
    var h: func(func() -> Void) -> Int
    init(h: func(func() -> Void) -> Int) { self.h = h }
}
'''
add('g3_late', S + '''func late(v: View[String]) -> Int { grow()
  println(v[0].upper())
  return 1 }
//@G{
var gq: Int = late(xs.view())
//@G}
func main() {
    println("{gq}")
}''')
add('g3_gl_lambda_issue', S + '''func apply(f: func() -> Void) {
    val v = xs.view()
    f()
    println(v[0].upper())
}
func hand(g: func() -> Void) { apply(g) }
object K {
    var h: func(func() -> Void) -> Void
    init(h: func(func() -> Void) -> Void) { self.h = h }
}
//@G{
val gl: func() -> Void = func() { val k = K(hand)
  k.h(grow) }
//@G}
//iron:borrow
func main() {
    gl()
}''')
HV = S + """func apply(f: func() -> Void) {
    val v = xs.view()
    f()
    println(v[0].upper())
}
func hand(g: func() -> Void) { apply(g) }
object K {
    var h: func(func() -> Void) -> Void
    init(h: func(func() -> Void) -> Void) { self.h = h }
}
func run(c: func() -> Void) -> Int { c()
  return 1 }
"""
FT = 'func(func() -> Void) -> Void'
FTI = 'func(func() -> Void) -> Int'
# statement forms (function values that return nothing), in a lambda kept in a global val and in a
# lambda run by a call in the initializer
shapes3 = {
 'field': ('', 'val k = K(hand)\n    k.h(grow)'),
 'field_inline': ('', 'K(hand).h(grow)'),
 'field_global': ('var gk: K = K(hand)\n', 'gk.h(grow)'),
 'param': (f'func go(r: {FT}) {{ r(grow) }}\n', 'go(apply)'),
 'list_element': (f'var hs: [{FT}] = [hand]\n', 'hs[0](grow)'),
 'map_value': (f'func mkm() -> Map[Int, {FT}] {{\n    var m: Map[Int, {FT}] = Map()\n    m.put(1, hand)\n    return m\n}}\nvar hm: Map[Int, {FT}] = mkm()\n', 'hm.get_or(1, hand)(grow)'),
 'call_result': (f'func pick() -> {FT} {{ return hand }}\n', 'pick()(grow)'),
 'var_value': (f'var hv: {FT} = hand\n', 'hv(grow)'),
 'val_value': (f'val hv: {FT} = hand\n', 'hv(grow)'),
 'lambda_given': ('var gk: K = K(hand)\n', 'gk.h(func() { grow() })'),
 'param_given': ('var gk: K = K(hand)\nfunc relay(p: func() -> Void) { gk.h(p) }\n', 'relay(grow)'),
}
for n, (helpers, call) in shapes3.items():
    add(f'g3_lambda_{n}', HV + helpers + f"""//@G{{
val gl: func() -> Void = func() {{
    {call}
}}
//@G}}
func main() {{
    gl()
}}""")
    add(f'g3_run_{n}', HV + helpers + f"""//@G{{
val gq: Int = run(func() {{
    {call}
}})
//@G}}
func main() {{
    println("{{gq}}")
}}""")
# expression forms (function values with a result), the call written in the initializer itself
shapes3i = {
 'param': (f'func go(r: {FTI}) -> Int {{ return r(grow) }}\n', 'go(apply)'),
 'list_element': (f'var hs: [{FTI}] = [hand]\n', 'hs[0](grow)'),
 'call_result': (f'func pick() -> {FTI} {{ return hand }}\n', 'pick()(grow)'),
 'var_value': (f'var hv: {FTI} = hand\n', 'hv(grow)'),
 'val_value': (f'val hv: {FTI} = hand\n', 'hv(grow)'),
 'param_given': (f'var hv: {FTI} = hand\nfunc relay(p: func() -> Void) -> Int {{ return hv(p) }}\n', 'relay(grow)'),
 'lambda_given': (f'var hv: {FTI} = hand\n', 'hv(func() { grow() })'),
}
for n, (helpers, call) in shapes3i.items():
    add(f'g3_init_{n}', H + helpers + f"""//@G{{
var gq: Int = {call}
//@G}}
func main() {{
    println("{{gq}}")
}}""")
HB = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var text: String = name(5)
func retext() { text = name(4) }
func apply(f: func() -> Void) {
    val b = text.bytes()
    f()
    println("{b[0]}")
}
func hand(g: func() -> Void) { apply(g) }
object K {
    var h: func(func() -> Void) -> Void
    init(h: func(func() -> Void) -> Void) { self.h = h }
}
func run(c: func() -> Void) -> Int { c()
  return 1 }
"""
add('g3_run_bytes', HB + """//@G{
val gq: Int = run(func() {
    K(hand).h(retext)
})
//@G}
func main() {
    println("{gq}")
}""")
add('g3_lambda_bytes', HB + """//@G{
val gl: func() -> Void = func() {
    K(hand).h(retext)
}
//@G}
func main() {
    gl()
}""")

# ---------------- group 4: shared handles (comment of 17:01)
B = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Book {
    var items: [String]
    init() { self.items = [name(30), name(31)] }
    func flush(f: func() -> Void) {
        val v = self.items.view()
        f()
        println(v[0].upper())
    }
    func more() { for i in range(100) { self.items.push(name(i)) } }
}
val GB = shared Book()
func hr(b: shared Book, f: func() -> Void) -> Int {
    b.flush(f)
    return 1
}
func l2r(a: shared Book, b: shared Book) -> Int { a.flush(func() { b.more() })
  return 1 }
func f(p: shared Book) -> Int { p.flush(func() { GB.more() })
  return 1 }
func chg() { GB.more() }
func one(n: Int) -> Int { return n }
func same(b: shared Book) -> shared Book { return b }
func run(c: func() -> Void) -> Int { c()
  return 1 }
object X {
    var n: Int
    init(a: shared Book, b: shared Book) {
        self.n = 1
        a.flush(func() { b.more() })
    }
}
'''
def g4(n, decl, show='N', pre=''):
    add(f'g4_{n}', B + pre + f'''//@G{{
{decl}
//@G}}
func main() {{
    println("{{{show}}}")
}}''')
g4('hr_lambda', 'val N = hr(GB, func() { GB.more() })')
g4('hr_lambda_var', 'var N = hr(GB, func() { GB.more() })')
g4('l2r', 'val N = l2r(GB, GB)')
g4('l2r_var', 'var N = l2r(GB, GB)')
g4('l2r_list_literal', 'val NS: [Int] = [l2r(GB, GB)]', show='NS[0]')
g4('l2r_argument', 'val N = one(l2r(GB, GB))')
g4('l2r_copy', 'val N = l2r(GB, GB.copy())')
g4('l2r_copy_first', 'val N = l2r(GB.copy(), GB)')
g4('l2r_same', 'val N = l2r(GB, GC)', pre='val GC = same(GB)\n')
g4('l2r_same_inline', 'val N = l2r(GB, same(GB))')
g4('f_global', 'val N = f(GB)')
g4('init_two_handles', 'val GX = X(GB, GB)', show='GX.n')
g4('hr_named', 'val N = hr(GB, chg)')
g4('hr_named_var', 'var N = hr(GB, chg)')
# the four with the clash in the body of a lambda written in the initializer (form of #2639)
g4('lam_run_flush', 'val N = run(func() { GB.flush(func() { GB.more() }) })')
g4('lam_run_flush_var', 'var N = run(func() { GB.flush(func() { GB.more() }) })')
g4('lam_run_l2r', 'val N = run(func() { l2r(GB, GB) })')
g4('lam_run_hr', 'val N = run(func() { hr(GB, chg) })')
add('g4_lam_val_flush', B + '''//@G{
val L: func() -> Void = func() { GB.flush(func() { GB.more() }) }
//@G}
func main() {
    L()
}''')
add('g4_lam_val_l2r', B + '''//@G{
val L: func() -> Int = func() -> Int { return l2r(GB, GB) }
//@G}
func main() {
    println("{L()}")
}''')

# ---------------- the comments of 2026-12-22
HO = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    readonly func label() -> String { return self.tag }
}
object Holder {
    var shape: Shape
    var note: String
    init(i: Int) {
        self.shape = Circle(name(i))
        self.note = name(i + 10)
    }
}
var xs: [Holder] = [Holder(1), Holder(2)]
func chg() {
    xs[0] = Holder(8)
    xs[1] = Holder(9)
}
interface Change { func go() -> Void }
object Doer impl Change {
    val k: Int
    func go() -> Void { chg() }
}
var gc: Change = Doer(1)
'''
for n, call in [('by_name', 'chg()'), ('interface', 'gc.go()')]:
    add(f'g5_holder_walk_{n}', HO + f'''func walk(v: View[Holder]) -> Int {{
    for s in v {{
        {call}
        println("{{s.shape.label().upper()}} {{s.note}}")
    }}
    return 1
}}
//@G{{
val g0 = walk(xs.view())
//@G}}
func main() {{
    println("{{g0}}")
}}''')
L = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    init(i: Int) { self.note = name(i + 10) }
}
var xs: [Holder] = [Holder(1), Holder(2)]
func chg() { for i in range(40) { xs.push(Holder(i)) } }
func first(p: *Holder) -> *Holder { return p }
object Keep {
    var p: *Holder
    init(p: *Holder) { self.p = p }
}
func mk(p: *Holder) -> Keep { return Keep(p) }
'''
add('g5_loan_first', L + '''//@G{
val gq: *Holder = first(xs[0])
//@G}
func main() {
    chg()
    println(gq.note.upper())
}''')
add('g5_loan_keep', L + '''//@G{
var gk: Keep = mk(xs[0])
//@G}
func main() {
    chg()
    println(gk.p.note.upper())
}''')
add('g5_loan_note', L + '''//@G{
var gn: String = first(xs[0]).note
//@G}
func main() {
    chg()
    println(gn.upper())
}''')


def inmain(s):
    m = re.search(r'//@G\{\n(.*?)//@G\}\n', s, re.S)
    body = m.group(1)
    rest = s[:m.start()] + s[m.end():]
    ind = ''.join('    ' + l + '\n' for l in body.splitlines())
    return re.sub(r'(func main\(\) \{\n)', lambda mm: mm.group(1) + ind, rest, count=1)


def verdict(ironc, path, mode):
    """'ok', the sorted error codes, or 'crash N'."""
    try:
        p = subprocess.run([ironc, 'check'] + ([mode] if mode else []) + [path],
                           capture_output=True, timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout'
    if p.returncode == 0:
        return 'ok'
    if p.returncode != 1:
        return 'crash %d' % p.returncode
    text = (p.stdout + p.stderr).decode('utf8', 'replace')
    return ','.join(sorted(set(re.findall(r'error\[(E\d+)\]', text)))) or 'rc 1'


def one(args):
    ironc, work, name, text = args
    paths = {}
    for kind, source in (('global', text.replace('//@G{\n', '').replace('//@G}\n', '')),
                         ('main', inmain(text))):
        paths[kind] = os.path.join(work, '%s__%s.iron' % (name, kind))
        with open(paths[kind], 'w') as f:
            f.write(source)
    out = []
    for mode in MODES:
        g = verdict(ironc, paths['global'], mode)
        m = verdict(ironc, paths['main'], mode)
        label = '%s %s' % (name, mode or 'default')
        if 'crash' in g or 'timeout' in g or 'crash' in m or 'timeout' in m:
            out.append('FAIL %s: no verdict (global %s, in main %s)' % (label, g, m))
        elif name in KNOWN:
            if '--borrow-check=off' not in mode and (g != 'ok' or m == 'ok'):
                out.append('FAIL %s: global %s, in main %s; listed against #%d as accepted in the '
                           'initializer and rejected in main: take it off KNOWN'
                           % (label, g, m, KNOWN[name]))
        elif '--borrow-check=off' in mode and name in DEFAULT_DIFFERS:
            pass
        elif (g == 'ok') != (m == 'ok'):
            out.append('FAIL %s: global %s, in main %s' % (label, g, m))
        elif '--borrow-check=off' not in mode and g == 'ok':
            out.append('FAIL %s: accepted' % label)
    return out


def main():
    ironc, work = sys.argv[1], sys.argv[2]
    os.makedirs(work, exist_ok=True)
    jobs = [(ironc, work, n, s) for n, s in sorted(progs.items())]
    fail = 0
    with concurrent.futures.ThreadPoolExecutor(4) as ex:
        for lines in ex.map(one, jobs):
            for line in lines:
                print(line)
                fail = 1
    for n in list(KNOWN) + list(DEFAULT_DIFFERS):
        if n not in progs:
            print('FAIL: %s is listed and is no program' % n)
            fail = 1
    print('view global calls: %d programs' % len(progs))
    if len(progs) != 98:
        print('FAIL: %d programs, want 98' % len(progs))
        fail = 1
    return fail


if __name__ == '__main__':
    sys.exit(main())
