#!/usr/bin/env python3
"""An object that a call reaches through a global (#3856, #3855).

A task has a shared object as `c`, and beside it the program makes a call that
uses the same object through a global. The call names neither. Every program
here is a kind of global that leads to the object (GLOBALS), a way for the
call to get there (WAYS) and a use (USES). `racing`: the object was put in the
global. `private`: another one was, and the program must be accepted.

Each is checked as one source, and with the global, the functions and the ways
in a compiled library, against its stub. MORE holds the programs outside the
table: the ones of the issues, the ways a local object gets to a global
without its name (LEAKS), and correct programs beside them.

Usage: unnamed_global_matrix.py BUILD_DIR [-j N] [--keep DIR] [CELL...]
       CELL is GLOBAL.WAY.USE.OBJECT, where any part may be `*`, or the name of
       one of MORE
"""
import argparse
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ACC = '''pub object Acc {
    pub var v: Int
    pub init(v: Int) { self.v = v }
}
'''
TYPES = ACC + '''pub object Pair {
    pub var a: shared Acc
    pub init(a: shared Acc) { self.a = a }
}
object Imp {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func bump() { self.a.v += 1 }
    readonly func look() -> Int { return self.a.v }
}
func look1(x: shared Acc?) -> Int {
    if x != null { return x.v }
    return 0
}
func bump1(x: shared Acc?) { if x != null { x.v += 1 } }
'''
# name: (the global, to put `a` there, to write the object, to read it)
GLOBALS = {
    'handle': ('var cur = shared Acc(1)', 'cur = a', 'cur.v += 1', 'cur.v'),
    'optional': ('var cur: shared Acc? = null', 'cur = a', 'bump1(cur)', 'look1(cur)'),
    'list': ('var cur: [shared Acc] = []', 'cur.push(a)', 'cur[0].v += 1', 'cur[0].v'),
    'map': ('var cur = Map[String, shared Acc]()', 'cur.put("k", a)', 'bump1(cur.get("k"))', 'look1(cur.get("k"))'),
    'object': ('val cur = shared Pair(shared Acc(1))', 'cur.a = a', 'cur.a.v += 1', 'cur.a.v'),
    'method': ('val cur = shared Imp(shared Acc(1))', 'cur.a = a', 'cur.bump()', 'cur.look()'),
}
FUNCTIONS = '''pub func add(a: shared Acc) { ADD }
pub func fire() { BUMP }
pub func peek() -> Int { return LOOK }
'''
RUNS = '''pub func run(f: func() -> Void) { f() }
pub func ask(f: func() -> Int) -> Int { return f() }
'''
# name: (declarations, before the task, to write, to read)
WAYS = {
    'direct': ('', '', 'fire()', 'peek()'),
    'returned': ('pub func get_f() -> func() -> Void { return fire }\npub func get_p() -> func() -> Int { return peek }\n',
                 'val f = get_f()\nval p = get_p()', 'f()', 'p()'),
    'lambda_returned': ('pub func lam_f() -> func() -> Void { return func() { fire() } }\n'
                        'pub func lam_p() -> func() -> Int { return func() -> Int { return peek() } }\n',
                        'val f = lam_f()\nval p = lam_p()', 'f()', 'p()'),
    'local': ('', 'val f = fire\nval p = peek', 'f()', 'p()'),
    'local_lambda': ('', 'val f = func() { fire() }\nval p = func() -> Int { return peek() }', 'f()', 'p()'),
    'element': ('', 'val fs: [func() -> Void] = [fire]\nval ps: [func() -> Int] = [peek]', 'fs[0]()', 'ps[0]()'),
    'field': ('pub object Hook {\n    val f: func() -> Void\n    val p: func() -> Int\n'
              '    pub init(f: func() -> Void, p: func() -> Int) {\n        self.f = f\n        self.p = p\n    }\n'
              '    pub readonly func go() { self.f() }\n    pub readonly func see() -> Int { return self.p() }\n}\n',
              'val h = Hook(fire, peek)', 'h.go()', 'h.see()'),
    'argument': (RUNS, '', 'run(fire)', 'ask(peek)'),
    'lambda_argument': (RUNS, '', 'run(func() { fire() })', 'ask(func() -> Int { return peek() })'),
    'global_function': ('val gf: func() -> Void = fire\nval gp: func() -> Int = peek\n'
                        'pub func run_g() { gf() }\npub func ask_g() -> Int { return gp() }\n', '', 'run_g()', 'ask_g()'),
    'global_var': ('var vf: func() -> Void = func() {}\nvar vp: func() -> Int = func() -> Int { return 0 }\n'
                   'pub func set_v() {\n    vf = fire\n    vp = peek\n}\n'
                   'pub func run_v() { vf() }\npub func ask_v() -> Int { return vp() }\n', 'set_v()', 'run_v()', 'ask_v()'),
    'global_list': ('var lf: [func() -> Void] = []\nvar lp: [func() -> Int] = []\n'
                    'pub func set_l() {\n    lf.push(fire)\n    lp.push(peek)\n}\n'
                    'pub func run_l() { for f in lf { f() } }\n'
                    'pub func ask_l() -> Int {\n    var s = 0\n    for p in lp { s += p() }\n    return s\n}\n',
                    'set_l()', 'run_l()', 'ask_l()'),
    'drop': ('object Fires {\n    val k: Int\n    drop { fire() }\n}\n'
             'object Peeks {\n    val k: Int\n    drop { if peek() < 0 { println("no") } }\n}\n'
             'pub func end_f() -> Int {\n    val d = Fires(1)\n    return d.k\n}\n'
             'pub func end_p() -> Int {\n    val d = Peeks(1)\n    return d.k\n}\n', '', 'end_f()', 'end_p()'),
    'interface': ('pub interface Go {\n    readonly func go()\n    readonly func see() -> Int\n}\n'
                  'object Does impl Go {\n    val k: Int\n    readonly func go() { fire() }\n'
                  '    readonly func see() -> Int { return peek() }\n}\npub func mk() -> Go { return Does(1) }\n',
                  'val o = mk()', 'o.go()', 'o.see()'),
    'implementor_field': ('pub interface Run {\n    readonly func go()\n    readonly func see() -> Int\n}\n'
                          'object Has impl Run {\n    val f: func() -> Void\n    val p: func() -> Int\n'
                          '    readonly func go() { self.f() }\n    readonly func see() -> Int { return self.p() }\n}\n'
                          'pub func mk_run() -> Run { return Has(fire, peek) }\n', 'val o = mk_run()', 'o.go()', 'o.see()'),
    'implementor_in_global': ('interface Act {\n    readonly func go()\n    readonly func see() -> Int\n}\n'
                              'object Acts impl Act {\n    val f: func() -> Void\n    val p: func() -> Int\n'
                              '    readonly func go() { self.f() }\n    readonly func see() -> Int { return self.p() }\n}\n'
                              'object Hold {\n    var s: Act\n    init(s: Act) { self.s = s.copy() }\n}\n'
                              'val hh = shared Hold(Acts(fire, peek))\npub func run_h() { hh.s.go() }\n'
                              'pub func ask_h() -> Int { return hh.s.see() }\n', '', 'run_h()', 'ask_h()'),
}
SEE = '''func see(c: shared Acc) -> Int {
    var s = 0
    for i in range(20000) { s += c.v }
    return s
}
func change(c: shared Acc) -> Int {
    for i in range(20000) { c.v += 1 }
    return 1
}
'''
# name: (what the task does, what the call beside it does)
USES = {'writes': ('see(c)', 'for i in range(20000) { WRITE }'),
        'reads': ('change(c)', 'var z = 0\nfor i in range(20000) { z += READ }\nprintln("{z >= 0}")')}
OBJECTS = {'racing': 'add(c)', 'private': 'add(shared Acc(7))'}


def indent(text):
    return ''.join(f'    {line}\n' for line in text.split('\n') if line)


def library_of(kind, ways):
    decl, add, bump, look = GLOBALS[kind]
    text = TYPES + decl + '\n' + FUNCTIONS.replace('ADD', add).replace('BUMP', bump).replace('LOOK', look)
    return text + ''.join(dict.fromkeys(WAYS[w][0] for w in ways))


def program_of(way, use, obj):
    _, before, write, read = WAYS[way]
    task, beside = USES[use]
    return SEE + 'func main() {\n' + indent(
        f'val c = shared Acc(0)\n{OBJECTS[obj]}\n{before}\nval t = spawn("t") {{ return {task} }}\n'
        + beside.replace('WRITE', write).replace('READ', read) + '\nprintln("{await t} {c.v >= 0}")') + '}\n'


# Ways a local object gets to the global `cur` that are not `add(c)`, and
# correct programs of the same shape. name: (declarations, before the task,
# does it race)
KEPT = ACC + '''var cur = shared Acc(1)
pub func add(a: shared Acc) { cur = a }
pub func fire() { cur.v += 1 }
pub func peek() -> Int { return cur.v }
'''
HOLDER = 'object Two {\n    var a: shared Acc\n    init(a: shared Acc) { self.a = a }\n}\n'
LEAKS = {
    'second_name': ('', 'val b = c\nadd(b)', True),
    'third_name': ('', 'val b = c\nval d = b\nadd(d)', True),
    'in_an_object': (HOLDER + 'func keep(p: Two) { cur = p.a }\n', 'val h = Two(c)\nkeep(h)', True),
    'in_a_shared_object': (HOLDER + 'func keep(p: shared Two) { cur = p.a }\n', 'val h = shared Two(c)\nkeep(h)', True),
    'in_a_list': ('func keep(p: [shared Acc]) { cur = p[0] }\n', 'val h = [c]\nkeep(h)', True),
    'pushed': ('func keep(p: [shared Acc]) { cur = p[0] }\n', 'var h: [shared Acc] = []\nh.push(c)\nkeep(h)', True),
    'lambda_adds': ('', 'val k = func() { add(c) }\nk()', True),
    'lambda_returns': ('', 'val k = func() -> shared Acc { return c }\nadd(k())', True),
    'lambda_assigns': ('', 'val k = func() { cur = c }\nk()', True),
    'task_adds': ('', 'val q = spawn("q") {\n    add(c)\n    return 1\n}\nval r = await q', True),
    'task_returns': ('', 'val q = spawn("q") { return c }\nval r = await q\nadd(r)', True),
    'weak': ('func keep(w: weak Acc) {\n    val s = w.shared()\n    if s != null { cur = s }\n}\n', 'keep(c.weak())', True),
    'counts_then_adds': ('var n = 0\nfunc count(c: shared Acc) {\n    n += 1\n    deeper(c)\n}\n'
                         'func deeper(c: shared Acc) { add(c) }\n', 'count(c)', True),
    'counts_and_returns': ('var n = 0\nfunc count(c: shared Acc) -> [shared Acc] {\n    n += 1\n    return [c]\n}\n',
                           'val l = count(c)\nadd(l[0])', True),
    'counts_into_argument': (HOLDER + 'var n = 0\nfunc count(p: shared Two, c: shared Acc) {\n    n += 1\n    p.a = c\n}\n',
                             'val two = shared Two(shared Acc(8))\ncount(two, c)\nval got = two.a\nadd(got)', True),
    'counts_and_drops': ('var n = 0\nobject Last {\n    val a: shared Acc\n    drop { cur = self.a }\n}\n'
                         'func count(c: shared Acc) {\n    n += 1\n    val k = Last(c)\n}\n', 'count(c)', True),
    'counts_and_hooks': ('var n = 0\nvar hook: func() -> Void = func() {}\n'
                         'func count(c: shared Acc) {\n    n += 1\n    hook = func() { add(c) }\n}\n'
                         'func later() { hook() }\n', 'count(c)\nlater()', True),
    'counts_by_value': ('val rr = add\nfunc count(c: shared Acc) { rr(c) }\n', 'count(c)', True),
    'counts_by_interface': ('interface Rg { readonly func reg(a: shared Acc) }\nobject R impl Rg {\n    val k: Int\n'
                            '    readonly func reg(a: shared Acc) { cur = a }\n}\nval rr: Rg = R(1)\n'
                            'func count(c: shared Acc) { rr.reg(c) }\n', 'count(c)', True),
    'reassigned': ('', 'var b = c\nb = shared Acc(2)\nb = c\nadd(b)', True),
    'nothing': ('', '', False),
    'only_named_again': ('', 'val b = c\nprintln("{b.v}")', False),
    'only_read_and_changed': ('', 'println("{see(c) >= 0}")\nprintln("{change(c)}")', False),
    'only_counted': ('var n = 0\nvar names: [String] = []\nfunc count(c: shared Acc, d: shared Acc, k: String) {\n'
                     '    n += c.v + d.v\n    names.push(k)\n}\n', 'count(c, shared Acc(2), "x")', False),
    'only_mixed_in': ('var sum = shared Acc(0)\nfunc mix(c: shared Acc) { sum.v += c.v }\n', 'mix(c)', False),
    'only_compared': ('', 'val o = shared Acc(4)\nprintln("{c == o}")', False),
    'only_in_a_lambda': ('', 'val k = func() { println("{c.v}") }\nk()', False),
    'other_added': ('', 'val o = shared Acc(4)\nadd(o)', False),
}

BESIDE = '''func main() {
    val c = shared Acc(0)
    %s
    val t = spawn("t") { return see(c) }
    for i in range(20000) { %s }
    println("{await t} {c.v >= 0}")
}
'''
# name: (the library, the program, does it race). Checked like the table.
MORE = {
    'issue_1': (KEPT + 'func bump(n: Int) { cur.v += n }\npub func get() -> func(Int) -> Void { return bump }\n',
                BESIDE % ('add(c)\n    val g = get()', 'g(1)'), True),
    'issue_2': (KEPT + 'pub func get() -> func() -> Void { return func() { fire() } }\n',
                BESIDE % ('add(c)\n    val g = get()', 'g()'), True),
    'issue_3': (ACC + '''interface Go { readonly func go() }
object Doer impl Go {
    val f: func() -> Void
    init(f: func() -> Void) { self.f = f }
    readonly func go() { self.f() }
}
object Has {
    var s: Go
    init(s: Go) { self.s = s.copy() }
}
val hh = shared Has(Doer(func() { }))
pub func keep(a: shared Acc) { hh.s = Doer(func() { a.v += 1 }) }
pub func fire() { hh.s.go() }
''', BESIDE % ('keep(c)', 'fire()'), True),
    'private_objects': (ACC + '''object Row {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
}
var rows: [Row] = []
pub func add(a: shared Acc) { rows.push(Row(a)) }
pub func fire() { rows[0].a.v += 1 }
''', BESIDE % ('add(c)', 'fire()'), True),
    'interface_values': (ACC + '''interface Go { func go() }
object Step impl Go {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func go() { self.a.v += 1 }
}
var steps: [Go] = []
pub func add(a: shared Acc) { steps.push(Step(a)) }
pub func fire() { steps[0].go() }
''', BESIDE % ('add(c)', 'fire()'), True),
    'drop_block': (KEPT + 'object Last {\n    val k: Int\n    drop { cur.v += 1 }\n}\n'
                   'pub func end() -> Int {\n    val l = Last(1)\n    return l.k\n}\n', BESIDE % ('add(c)', 'end()'), True),
    'library_that_counts': (KEPT + 'var n = 0\npub func count(a: shared Acc) { n += a.v }\n', BESIDE % ('count(c)', 'fire()'), False),
    'library_links_and_puts': (ACC.replace('init(v: Int) { self.v = v }', 'init(v: Int) {\n        self.v = v\n        self.me = null\n    }\n'
                                           '    pub func reg() {\n        val m = self.me\n        if m != null { cur = m }\n    }')
                               .replace('var v: Int', 'var v: Int\n    var me: shared Acc?', 1) + 'var cur = shared Acc(1)\n'
                               'pub func link(a: shared Acc) { a.me = a }\npub func fire() { cur.v += 1 }\n',
                               BESIDE % ('link(c)\n    c.reg()', 'fire()'), True),
    'object_of_another_type': (KEPT, '''object Log {
    var n: Int
    init(n: Int) { self.n = n }
}
func count(l: shared Log) -> Int {
    for i in range(20000) { l.n += 1 }
    return l.n
}
func main() {
    val c = shared Acc(0)
    add(c)
    val l = shared Log(0)
    val t = spawn("t") { return count(l) }
    for i in range(20000) { fire() }
    println("{await t} {c.v} {l.n}")
}
''', False),
    'after_the_task': (KEPT, '''func main() {
    val c = shared Acc(0)
    add(c)
    val t = spawn("t") { return see(c) }
    println("{await t}")
    fire()
}
''', False),
}
for _n, (_d, _b, _r) in LEAKS.items():
    for _u, _task, _call in (('write', 'see(c)', 'fire()'), ('read', 'change(c)', 'println("{peek()}")'),
                             ('write_by_value', 'see(c)', 'f()'), ('read_by_value', 'change(c)', 'println("{p()}")')):
        if _n == 'only_in_a_lambda' and _u == 'write_by_value':
            continue  # (Refused, and need not be: `f` may be the lambda.)
        MORE[f'{_n}_{_u}'] = (None, KEPT + _d + 'func get_f() -> func() -> Void { return fire }\n'
                              'func get_p() -> func() -> Int { return peek }\n' + SEE + 'func main() {\n' + indent(
            f'val c = shared Acc(0)\n{_b}\nval f = get_f()\nval p = get_p()\nval t = spawn("t") {{ return {_task} }}\n'
            f'for i in range(20000) {{ {_call} }}\nprintln("{{await t}} {{c.v >= 0}}")') + '}\n', _r)

# An object that leads back to itself, when it is put in the global, and where it
# comes from. name: (the program after KEPT, does it race)
NODE = '''object Node {
    var v: Int
    var me: shared Node?
    init(v: Int) {
        self.v = v
        self.me = null
    }
    func reg() {
        val m = self.me
        if m != null { home = m }
    }
}
var home = shared Node(1)
func go_home() { home.v += 1 }
func link(a: shared Node) { a.me = a }
func walk(c: shared Node) -> Int {
    for i in range(20000) { c.v += 1 }
    return 1
}
func main() {
    val c = shared Node(0)
%s    c.reg()
    val t = spawn("t") { return walk(c) }
    for i in range(20000) { go_home() }
    println("{await t}")
}
'''
TURNS = '''func main() {
    for i in range(3) {
        val c = MAKE
        val t = spawn("t") { return change(c) }
        BESIDE
    }
}
'''
TWICE = '''func main() {
    val c = shared Acc(0)
    for i in range(3) {
        val t = spawn("t") { return change(c) }
        println("{peek()}")
        println("{await t}")
        add(c)
    }
}
'''
LATE = 'println("{peek()}")\n        println("{await t}")\n        add(c)'
WHOLE = {
    'self_link': (NODE % '    link(c)\n', True),
    'put_after_the_await': (TURNS.replace('MAKE', 'shared Acc(i)').replace('BESIDE', LATE), False),
    'put_before_the_await': (TURNS.replace('MAKE', 'shared Acc(i)').replace(
        'BESIDE', 'add(c)\n        println("{peek()}")\n        println("{await t}")'), True),
    'put_after_and_started_again': (TWICE, True),
    'put_after_in_a_lambda_run_twice': ('''func main() {
    val c = shared Acc(0)
    val k = func() {
        val t = spawn("t") { return change(c) }
        println("{peek()}")
        println("{await t}")
    }
    k()
    add(c)
    k()
}
''', True),
    'made_by_a_function': ('func make(n: Int) -> shared Acc {\n    val a = shared Acc(n)\n    a.v += 1\n    return a\n}\n'
                           + TURNS.replace('MAKE', 'make(i)').replace('BESIDE', LATE), False),
    'made_and_put': ('func make(n: Int) -> shared Acc {\n    val a = shared Acc(n)\n    add(a)\n    return a\n}\n'
                     + TURNS.replace('MAKE', 'make(i)').replace('BESIDE', LATE), True),
    'made_or_had': ('func make(n: Int) -> shared Acc {\n    if n > 0 { return cur }\n    return shared Acc(n)\n}\n'
                    + TURNS.replace('MAKE', 'make(i)').replace('BESIDE', LATE), 'E0380'),
    'var_new_each_time': ('''func main() {
    var c = shared Acc(0)
    if peek() > 5 { c = shared Acc(2) }
    val t = spawn("t") { return change(c) }
    println("{peek()}")
    println("{await t}")
}
''', False),
    'var_given_the_other': ('''func main() {
    var c = shared Acc(0)
    if peek() < 5 { c = cur }
    val t = spawn("t") { return change(c) }
    println("{peek()}")
    println("{await t}")
}
''', 'E0380'),
}
# The method an interface call runs is that of any implementor, whatever the
# default body of the interface does.
IFACE = '''interface Uses {
    func id() -> Int
    func use(a: shared Acc) { %s }
    func make() -> shared Acc { return shared Acc(0) }
}
object Plain impl Uses {
    val k: Int
    func id() -> Int { return 1 }
}
object Other impl Uses {
    val k: Int
    func id() -> Int { return 2 }
    func use(a: shared Acc) { %s }
    func make() -> shared Acc { return %s }
}
func pick(n: Int) -> Uses {
    if n > 5 { return Other(1) }
    return Plain(1)
}
func main() {
    var u = pick(peek())
    val c = %s
    u.use(c)
    val t = spawn("t") { return see(c) }
    for i in range(20000) { fire() }
    println("{await t}")
}
'''
NEW = 'shared Acc(0)'
WHOLE.update({
    'interface_keeps_nothing': (IFACE % ('a.v += 1', 'println("{a.v}")', NEW, NEW), False),
    'interface_default_puts': (IFACE % ('cur = a', 'a.v += 1', NEW, NEW), True),
    'interface_implementor_puts': (IFACE % ('a.v += 1', 'cur = a', NEW, NEW), True),
    'interface_makes': (IFACE % ('a.v += 1', 'a.v += 2', NEW, 'u.make()'), False),
    'interface_implementor_hands_the_global': (IFACE % ('a.v += 1', 'a.v += 2', 'cur', 'u.make()'), True),
    # Each function returns what the next one does, twelve times: read once.
    'long_chain_of_makers': (''.join(
        f'func make{i}(n: Int) -> shared Acc {{\n' + ''.join(f'    if n == {k} {{ return make{i + 1}(n) }}\n' for k in range(12))
        + f'    return make{i + 1}(n)\n}}\n' for i in range(7)) + 'func make7(n: Int) -> shared Acc { return shared Acc(n) }\n'
        + TURNS.replace('MAKE', 'make0(i)').replace('BESIDE', LATE), False),
})
for _n, (_t, _r) in WHOLE.items():
    MORE[_n] = (None, KEPT + SEE + _t, _r)

# What a call beside the task does with an object that a function reads through a
# global (#3856): a method that is not `readonly` may write nothing, may write
# the object, or what it leads to. The task has `c`, which the global has too
# (`shared`), or an object of its own.
GIVEN = ACC + '''pub object Node {
    pub var v: Int
    pub var xs: [Int]
    pub var p: shared Acc
    pub var next: shared Node?
    pub init(v: Int) {
        self.v = v
        self.xs = [1]
        self.p = shared Acc(1)
        self.next = null
    }
    pub func num() -> Int { return self.v }
    pub func part() -> shared Acc { return self.p }
    pub func child() -> shared Node {
        val n = self.next
        if n != null { return n }
        return shared Node(0)
    }
    //iron:noborrow
    pub func by_raw() {
        val q = Ptr.cast[Acc](Ptr.of(self.v))
        q.v = 5
    }
    pub func by_raw_inside() { self.by_raw() }
    //iron:noborrow
    pub func by_address() {
        val q = Ptr.of(self.v)
        write_int(q)
    }
    pub func by_address_inside() { self.by_address() }
    pub func total() -> Int {
        var s = 0
        for x in self.xs { s += x }
        return s + self.num() + self.p.v
    }
    pub func bump() { self.v = self.v + 1 }
    pub func by_other() { self.bump() }
    pub func by_item() { self.xs[0] = 5 }
    pub func by_push() { self.xs.push(5) }
    pub func by_loop() { for i in range(3) { self.v += i } }
    pub func by_defer() { defer { self.v = 3 } }
    pub func by_view() { put(self.xs.view_mut()) }
    pub func by_var() { set_var(self) }
    pub func by_part() { self.p.v += 1 }
    pub func by_part_given() { add_to(self.p) }
    pub func by_part_named() {
        val q = self.p
        q.v += 1
    }
    pub func by_lambda() {
        val q = self.p
        val f = func() { q.v += 1 }
        f()
    }
    pub func by_task() {
        val q = self.p
        val t = spawn("in") { q.v += 1 }
        await t
    }
    pub func by_next() {
        val n = self.next
        if n != null { n.v = 4 }
    }
}
interface Act { func go(n: shared Node) }
object Adder impl Act {
    val k: Int
    func go(n: shared Node) { n.v += self.k }
}
object Ends {
    val q: shared Acc
    drop { self.q.v += 1 }
}
//iron:noborrow
func write_int(q: *unchecked Int) {
    val r = Ptr.cast[Acc](q)
    r.v = 5
}
func put(s: ViewMut[Int]) { s[0] = 3 }
func set_var(var n: Node) { n.v = 4 }
func add_to(a: shared Acc) { a.v += 1 }
pub func only_num(n: shared Node) -> Int { return n.num() }
pub func write(n: shared Node) { n.v += 1 }
pub func write_twice(n: shared Node) { write(n) }
pub func write_part(n: shared Node) {
    val m = n
    m.p.v += 1
}
pub func write_in_lambda(n: shared Node) {
    run_it(func(x: Int) { n.v += x })
}
func run_it(f: func(Int) -> Void) { f(1) }
pub func write_at_end(n: shared Node) { val e = Ends(n.p) }
pub func write_by_interface(n: shared Node) {
    var a: Act = Adder(1)
    a.go(n)
}
pub func write_again(n: shared Node, k: Int) { if k > 0 { write_again(n, k - 1) } else { n.v = 1 } }
pub func make() -> shared Node {
    val n = shared Node(1)
    n.next = shared Node(2)
    return n
}
var cur = make()
val apart = make()
pub func keep(n: shared Node) { cur = n }
pub func look() -> Int { return cur.v + cur.xs[0] }
pub func look_part() -> Int { return cur.p.v }
pub func look_next() -> Int {
    val n = cur.next
    if n != null { return n.v }
    return 0
}
pub func look_apart() -> Int { return apart.v }
pub func only_name() -> Bool {
    val n = cur
    return n == apart
}
'''
GIVEN_WRITES = {  # what the task does: what reads it
    'c.by_raw()': 'look', 'c.by_raw_inside()': 'look', 'c.by_address()': 'look',
    'c.by_address_inside()': 'look',
    'c.bump()': 'look', 'c.by_other()': 'look', 'c.by_item()': 'look', 'c.by_push()': 'look', 'c.by_loop()': 'look',
    'c.by_defer()': 'look', 'c.by_view()': 'look', 'c.by_var()': 'look', 'c.by_part()': 'look_part',
    'c.by_part_given()': 'look_part', 'c.by_part_named()': 'look_part', 'c.by_lambda()': 'look_part',
    'c.by_task()': 'look_part', 'c.by_next()': 'look_next', 'c.part().v = 3': 'look_part', 'c.child().v = 3': 'look_next',
    'c.v = 1': 'look', 'c.p.v = 1': 'look_part', 'write(c)': 'look', 'write_twice(c)': 'look', 'write_part(c)': 'look_part',
    'write_in_lambda(c)': 'look', 'write_at_end(c)': 'look_part', 'write_by_interface(c)': 'look', 'write_again(c, 2)': 'look',
}
GIVEN_READS = ('println("{c.num()}")', 'println("{c.total()}")', 'println("{c.child().v}")', 'println("{c.part().v}")',
               'println("{only_num(c)}")')


def given(task, call, put='keep(c)'):
    return ('func main() {\n    val c = shared Node(0)\n    %s\n    val t = spawn("t") { %s }\n    println("{%s()}")\n'
            '    await t\n}\n' % (put, task, call))


for _t, _call in GIVEN_WRITES.items():
    MORE[f'given.{_t}'.replace(' ', '')] = (GIVEN, given(_t, _call), True)
for _t in GIVEN_READS:
    for _call in ('look', 'look_part', 'look_next', 'look_apart'):
        MORE[f'given.only_reads.{GIVEN_READS.index(_t)}.{_call}'] = (GIVEN, given(_t, _call), False)
# `c` is where the global leads, and what is read is another object; the last
# one puts it under that one.
for _t in ('c.bump()', 'c.v = 1', 'write(c)', 'c.by_item()'):
    MORE[f'given.apart.{_t}'.replace(' ', '')] = (None, GIVEN + SEE + given(_t, 'look_apart'), False)
    MORE[f'given.only_named.{_t}'.replace(' ', '')] = (GIVEN, given(_t, 'only_name'), False)
MORE['given.linked'] = (None, GIVEN + SEE + 'pub func link(n: shared Node) { n.next = apart }\n'
                        + given('c.by_next()', 'look_apart', 'link(c)'), 'E0380')
# Two globals, each with an object of its own (the program of the pull request).
TWO_GLOBALS = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    func num() -> Int { return self.v }
}
func chain() -> shared Cell { return shared Cell(1) }
val G = chain()
val H = chain()
func look_g() -> Int { return G.v }
func look_h() -> Int { return H.v }
func main() {
    val t = spawn("t") { TASK }
    println("{CALL}")
    await t
}
'''
for _n, _t, _call, _r in (('reads_other', 'println("{G.num()}")', 'look_h()', False),
                          ('reads_same', 'println("{G.num()}")', 'look_g()', False),
                          ('writes_same', 'G.v = 2', 'look_g()', 'E0380')):
    MORE['two_globals.' + _n] = (None, TWO_GLOBALS.replace('TASK', _t).replace('CALL', _call), _r)

# The object is read or written by code that the call does not name, or through
# a value that is not followed to it: a lock or a channel that the callee makes,
# a function it is given, a `drop`, `copy` or `hash`, an `init` with a name.
# (what the library has, what the task does, what runs beside it)
HIDDEN = '''pub object Acc {
    pub var v: Int
    pub init(v: Int) { self.v = v }
}
pub object Node {
    pub var v: Int
    pub val p: shared Acc
    pub init(v: Int) {
        self.v = v
        self.p = shared Acc(v)
    }
}
var cur = shared Node(1)
pub func keep(n: shared Node) { cur = n }
PART
'''
PEEK = 'pub func peek() -> Int { return cur.v + cur.p.v }'
HIDDEN_WAYS = {
    'lock_writes': ('pub func bump(n: shared Node) {\n    val m = Mutex[shared Node](n)\n    m.lock().get().v += 1\n}\n' + PEEK,
                    'bump(c)', 'peek()'),
    'lock_reads': ('pub func peek() -> Int {\n    val m = Mutex[shared Node](cur)\n    return m.lock().get().v\n}',
                   'c.v = 1', 'peek()'),
    'channel_writes': ('pub func bump(n: shared Node) {\n    val ch = Channel[shared Acc](1)\n    ch.send(n.p)\n'
                       '    ch.recv().v += 1\n}\n' + PEEK, 'bump(c)', 'peek()'),
    'channel_reads': ('pub func peek() -> Int {\n    val ch = Channel[shared Acc](1)\n    ch.send(cur.p)\n'
                      '    return ch.recv().v\n}', 'c.p.v = 1', 'peek()'),
    'awaited_reads': ('pub func peek() -> Int {\n    val q = cur\n    val t = spawn("in") { return q }\n    val r = await t\n'
                      '    return r.v\n}', 'c.v = 1', 'peek()'),
    'given_function_reads': ('func give() -> shared Node { return cur }\nfunc via(f: func() -> shared Node) -> Int { return f().v }\n'
                             'pub func peek() -> Int { return via(give) }', 'c.v = 1', 'peek()'),
    'drop_reads': ('pub object Ends {\n    val q: shared Node\n    drop { if self.q.v < 0 { println("no") } }\n}\n'
                   'pub func peek() -> Int {\n    val e = [Ends(cur)]\n    return e.len()\n}', 'c.v = 1', 'peek()'),
    'drop_writes': ('pub object Ends {\n    val q: shared Node\n    drop { self.q.v = 1 }\n}\n'
                    'pub func bump(n: shared Node) { val e = [Ends(n)] }\n' + PEEK, 'bump(c)', 'peek()'),
    'copy_reads': ('pub object Twin {\n    val q: shared Node\n    copy { if self.q.v < 0 { println("no") } }\n}\n'
                   'func again(e: Twin) -> Int {\n    val k = e.copy()\n    return 1\n}\n'
                   'pub func peek() -> Int { return again(Twin(cur)) }', 'c.v = 1', 'peek()'),
    'hash_reads': ('pub object Key impl Hashable {\n    val q: shared Node\n    pure func hash() -> Int { return self.q.v }\n'
                   '    pure func equals(other: Hashable) -> Bool { return true }\n}\n'
                   'pub func peek() -> Int {\n    var s = Set[Key]()\n    s.add(Key(cur))\n    return s.len()\n}', 'c.v = 1', 'peek()'),
    'init_reads': ('pub object Reg {\n    pub var k: Int\n    pub init of(n: shared Node) { self.k = n.v }\n}\n'
                   'pub func peek() -> Int { return Reg.of(cur).k }', 'c.v = 1', 'peek()'),
    'init_writes': ('pub object Reg {\n    pub var k: Int\n    pub init of(n: shared Node) {\n        self.k = 1\n        n.v += 1\n'
                    '    }\n}\npub func bump(n: shared Node) { val r = Reg.of(n) }\n' + PEEK, 'bump(c)', 'peek()'),
    'named_init_writes': ('pub object Reg {\n    pub var k: Int\n    pub init of(n: shared Node) {\n        self.k = 1\n        n.v += 1\n'
                          '    }\n}\n' + PEEK, 'val r = Reg.of(c)', 'peek()'),
}
# Correct and refused (#3873): the object is put in a value that the callee
# makes, or given to an `init` of a compiled library, and is then taken for one
# that a global may lead to.
OVER = {('lock_writes', 'source'), ('channel_writes', 'source'), ('channel_reads', 'source'), ('drop_writes', 'source'),
        ('named_init_writes', 'stub')}
for _n, (_p, _t, _c) in HIDDEN_WAYS.items():
    for _o, _k, _r in (('racing', 'keep(c)', True), ('private', 'keep(shared Node(7))', False)):
        _library = HIDDEN.replace('PART', _p)
        _app = '''func main() {
    val c = shared Node(0)
    KEEP
    val t = spawn("t") { TASK }
    println("{CALL}")
    await t
}
'''.replace('KEEP', _k).replace('TASK', _t).replace('CALL', _c)
        # A library cannot use these types yet (#2540).
        _alone = any(t in _p for t in ('Mutex[', 'Channel[', 'Set['))
        MORE[f'hidden.{_n}.{_o}'] = (None, _library + _app, _r) if _alone else (_library, _app, _r)

# An object inside a local gets to the global `stash` in some way, and the task
# writes it by a call that is given the local. With no such way both the local
# and what it leads to are its own.
INNER = '''object Leaf {
    var v: Int
    init(v: Int) { self.v = v }
}
var stash = shared Leaf(1)
object Node {
    var v: Int
    var p: shared Leaf
    init(v: Int) {
        self.v = v
        self.p = shared Leaf(1)
    }
    func leaf() -> shared Leaf { return self.p }
    func out() { stash = self.p }
    func by_leaf() { self.p.v += 1 }
}
func keepn(n: shared Node) { stash = n.p }
func wl(n: shared Node) { n.p.v += 1 }
func fresh() -> shared Node {
    val n = shared Node(1)
    stash = n.p
    return n
}
func peek() -> Int { return stash.v }
func main() {
    val c = MADE
    WAY
    val t = spawn("t") { TASK }
    println("{peek()}")
    await t
}
'''
INNER_WAYS = {
    'none': ('println("x")', False), 'part_read': ('println("{c.p.v}")', False),
    'direct': ('stash = c.p', True), 'named': ('val q = c.p\n    stash = q', True), 'method': ('c.out()', True),
    'got': ('stash = c.leaf()', True), 'given': ('keepn(c)', True), 'second_name': ('val d = c\n    stash = d.p', True),
    'list': ('val l = [c.p]\n    stash = l[0]', True), 'lambda': ('val f = func() { stash = c.p }\n    f()', True),
    'task': ('val k = spawn("k") { return c.p }\n    stash = await k', True), 'factory': ('println("x")', True),
    'channel': ('val ch = Channel[shared Leaf](1)\n    ch.send(c.p)\n    stash = ch.recv()', True),
}
for _n, (_w, _r) in INNER_WAYS.items():
    for _t in ('c.by_leaf()', 'wl(c)'):
        MORE[f'inner.{_n}.{_t}'] = (None, INNER.replace('MADE', 'fresh()' if _n == 'factory' else 'shared Node(0)')
                                    .replace('WAY', _w).replace('TASK', _t), _r)

# What a call writes that its signature does not show: the object of a `weak`
# handle, of a `shared` one given to a `var` parameter, or, by a `readonly`
# method, one that the receiver leads to; and an `init` that puts an inner
# object in a lock or a channel. (what the task runs, how `leaf` gets the object)
SAID = '''object Leaf {
    var v: Int
    init(v: Int) { self.v = v }
}
object Case {
    val a: shared Leaf
    readonly func go() { bump(self.a) }
}
object Pub {
    var p: shared Leaf
    init(v: Int) {
        self.p = shared Leaf(v)
        KEPT
    }
}
var leaf = shared Leaf(1)
val slot = Mutex[Case](Case(shared Leaf(1)))
val line = Channel[shared Leaf](4)
func bump(l: shared Leaf) { l.v += 1 }
func by_weak(w: weak Leaf) {
    val s = w.shared()
    if s != null { s.v += 1 }
}
func by_var(var h: shared Leaf) { h.v += 1 }
func bump_in(c: shared Pub) { c.p.v += 1 }
func keep(l: shared Leaf) { leaf = l }
func look() -> Int { return leaf.v }
func main() {
    val l = shared Leaf(0)
    val w = l.weak()
    val b = shared Case(l)
    val c = shared Pub(1)
    PUT
    val t = spawn("t") { TASK }
    println("{look()}")
    await t
}
'''
for _n, _t, _k, _p in (('readonly', 'b.go()', '', 'keep(l)'), ('weak', 'by_weak(w)', '', 'keep(l)'),
                       ('var', 'var h = l\n        by_var(h)', '', 'keep(l)'),
                       ('init_lock', 'bump_in(c)', 'slot.lock().set(Case(self.p))', 'keep(slot.lock().get().a)'),
                       ('init_channel', 'bump_in(c)', 'line.send(self.p)', 'keep(line.recv())')):
    MORE[f'said.{_n}.racing'] = (None, SAID.replace('PUT', _p).replace('TASK', _t).replace('KEPT', _k), True)
MORE['said.init_lock.private'] = (None, SAID.replace('PUT', 'println("x")').replace('TASK', 'bump_in(c)').replace('KEPT', ''), False)
# A `weak` handle that the code beside a task writes by: the task reads the object itself.
MORE['said.weak.beside'] = (None, SAID.replace('PUT', 'println("x")').replace('KEPT', '').replace('TASK', 'println("{l.v}")')
                            .replace('println("{look()}")', 'by_weak(w)'), True)

# Two libraries with a private global of one name: (one, other, program, race).
# (With `tick()` in the loop the program is refused and need not be: a stub
# names a private global without its library.)
TWO = {
    'one_name': (KEPT, 'var cur = 0\npub func tick() { cur += 1 }\n', BESIDE % ('add(c)\n    tick()', 'fire()'), True),
}


def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=600, **kw)


def stub_of(tools, work, name, source, package='svc'):
    """The stub of a library with that source."""
    where = os.path.join(work, 'lib-' + name)
    os.makedirs(os.path.join(where, 'src'))
    with open(os.path.join(where, 'iron.toml'), 'w') as f:
        f.write(f'[package]\nname = "{package}"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(where, 'src', 'lib.iron'), 'w') as f:
        f.write(source)
    r = run([os.path.join(tools, 'iron'), 'build'], cwd=where)
    if r.returncode:
        raise RuntimeError(f'library {name} does not build\n{r.stdout}')
    with open(os.path.join(where, 'target', f'{package}.iron-stub')) as f:
        return f.read()


def packed(stubs, app):
    text = ''.join(f'-- @file: "{n}.iron-stub" @line: 1 @lines: {s.count(chr(10))}\n{s}' for n, s in stubs)
    return text + f'-- @file: "app.iron" @line: 1\n{app}'


def cell(tools, work, name, side, text, races):
    if name.startswith('hidden.') and (name.split('.')[1], side) in OVER:
        races = True
    path = os.path.join(work, f'{name}-{side}.iron')
    with open(path, 'w') as f:
        f.write(text)
    problems = []
    for mode in ('off', 'on', 'strict'):
        r = run([os.path.join(tools, 'ironc'), 'check', '--no-borrow-cache', f'--borrow-check={mode}'] +
                (['--packed-source'] if side == 'stub' else []) + [path])
        codes = sorted(set(re.findall(r'^error\[(E\d+)\]', r.stdout, re.M)))
        want = ['E0379'] if races and mode != 'off' else []
        if want and races == 'E0380':  # (The task is seen to write the global itself.)
            want = ['E0380']
        elif want and 'E0380' in codes:
            codes.remove('E0380')
        if codes != want or bool(r.returncode) != bool(want):
            problems.append(f'{name} {side} {mode}: {" ".join(codes) or r.returncode}, {" ".join(want) or "ok"} expected\n'
                            + r.stdout[:1500])
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('cells', nargs='*')
    a = ap.parse_intermixed_args()
    a.build = os.path.abspath(a.build)
    work = a.keep or tempfile.mkdtemp(prefix='unnamed-global-')
    os.makedirs(work, exist_ok=True)

    def wanted(name):
        return not a.cells or any(fnmatch.fnmatchcase(name, c) for c in a.cells)

    table = [(g, w, u, o) for g in GLOBALS for w in WAYS for u in USES for o in OBJECTS if wanted(f'{g}.{w}.{u}.{o}')]
    more = [n for n in MORE if wanted(n)]
    two = [n for n in TWO if wanted(n)]
    jobs, problems = [], []
    with ThreadPoolExecutor(a.j) as pool:
        # One library for each kind of global has all the ways, but for the
        # `drop` blocks: with those in it `hh.s.go()` is refused (E0377).
        # A library cannot use Map yet (#2540): that kind has its source only.
        kinds = [g for g in dict.fromkeys(c[0] for c in table) if g != 'map']
        sources = {g: library_of(g, [w for w in WAYS if w != 'drop']) for g in kinds}
        sources.update({g + '-drop': library_of(g, ['drop']) for g in kinds})
        sources.update({n: MORE[n][0] for n in more if MORE[n][0]})
        # The programs of one library share its stub.
        built = {s: pool.submit(stub_of, a.build, work, re.sub(r'\W', '_', n), s) for s, n in
                 {s: n for n, s in sources.items()}.items()}
        stubs = {n: built[s] for n, s in sources.items()}
        for n in two:
            for k, package in enumerate(('svc', 'aux')):
                stubs[f'{n}-{package}'] = pool.submit(stub_of, a.build, work, f'{n}-{package}', TWO[n][k], package)
        for g, w, u, o in table:
            app, name = program_of(w, u, o), f'{g}.{w}.{u}.{o}'
            jobs.append((name, 'source', library_of(g, [w]) + app, o == 'racing'))
            if g != 'map':
                jobs.append((name, 'stub', packed([('svc', stubs[g + '-drop' * (w == 'drop')].result())], app), o == 'racing'))
        for n in more:
            library, app, races = MORE[n]
            if library:
                app = SEE + app
                jobs.append((n, 'stub', packed([('svc', stubs[n].result())], app), races))
            jobs.append((n, 'source', (library or '') + app, races))
        for n in two:
            both = [(p, stubs[f'{n}-{p}'].result()) for p in ('svc', 'aux')]
            jobs.append((n, 'stub', packed(both, SEE + TWO[n][2]), TWO[n][3]))
        for found in pool.map(lambda j: cell(a.build, work, *j), jobs):
            problems += found
    if not a.keep:
        shutil.rmtree(work)
    if problems or not jobs:
        print('\n'.join(problems[:40]))
        print(f'unnamed_global_matrix FAILED: {len(problems)} of {3 * len(jobs)} checks')
        return 1
    print(f'unnamed_global_matrix OK: {len(jobs)} programs, {3 * len(jobs)} checks')
    return 0


if __name__ == '__main__':
    sys.exit(main())
