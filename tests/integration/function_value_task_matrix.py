#!/usr/bin/env python3
"""A `shared` handle given to a function value whose lambda starts a task (#2557).

The lambda is made by another function, or a function hands its parameter to a
lambda of its own. Neither shows in the caller, which goes on using the
object while the task may run. The cells are the ways the function value is
made, kept and called, by the ways the handle gets to it. A racing program
must be E0379 in a function marked `//iron:borrow`, with `on` and with
`strict`; a correct one must pass.

    function_value_task_matrix.py IRONC [--jobs N] [--keep DIR] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile

PRELUDE = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    func bump() { self.v += 1 }
}
object Holder {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
}
func look(c: shared Cell) -> Int {
    var s = 0
    for k in range(20000) { s = s + c.v }
    return s
}
'''

# What the starter does after the task may have started.
WRITES = 'for k in range(20000) { cell.bump() }\nprintln("{cell.v}")'

# name: (declarations, the text of `main` after `val cell = shared Cell(0)`,
# what `main` does at its end)

# Programs with a race. 80 of the 99 were accepted before #2557.
RACES = {
    'branch_write': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''if cell.v == 0 { go(cell) }''', WRITES),
    'chan': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val ch = Channel[func(shared Cell) -> Void](1)
ch.send(make())
val f = ch.recv()
f(cell)''', WRITES),
    'chan_param': ('''func rd(ch: Channel[func(shared Cell) -> Void], c: shared Cell) { val f = ch.recv()
    f(c) }''',
        '''val ch = Channel[func(shared Cell) -> Void](1)
ch.send(func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } })
rd(ch, cell)''', WRITES),
    'compose': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
func wrap(f: func(shared Cell) -> Void) -> func(shared Cell) -> Void { return func(c: shared Cell) { f(c) } }''',
        '''val g = wrap(make())
g(cell)''', WRITES),
    'defer_make': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''if true { val f = make()
    defer f(cell)
    println("x") }''', WRITES),
    'defer_write': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''defer cell.bump()
go(cell)
println("x")''', ''),
    'direct': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''make()(cell)''', WRITES),
    'enum': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
enum E { Has(func(shared Cell) -> Void), No }''',
        '''val e = E.Has(make())
match e { E.Has(f) -> { f(cell) } E.No -> { println("no") } }''', WRITES),
    'field': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
object Box1 { val f: func(shared Cell) -> Void }''',
        '''val b = Box1(make())
b.f(cell)''', WRITES),
    'field_loc': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
object Box1 { val f: func(shared Cell) -> Void }''',
        '''val b = Box1(make())
val f = b.f
f(cell)''', WRITES),
    'generic_make': ('''func gm[T](x: T) -> func(shared Cell) -> Void { return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } } }''',
        '''val f = gm[Int](1)
f(cell)''', WRITES),
    'go_alias': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    val g = f
    g(c)
}''',
        '''go(cell)''', WRITES),
    'go_await_two': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { val t = spawn("t") { println("task {look(d)}") return 0 }
        spawn("t") { println("task {look(d)}") return 0 }
        await t }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_capt_var': ('''func go(c: shared Cell) {
    var e = shared Cell(8)
    val set = func() { e = c }
    val f = func() { spawn("t") { println("task {look(e)}") return 0 } }
    set()
    f()
}''',
        '''go(cell)''', WRITES),
    'go_chan': ('''func go(c: shared Cell) {
    val ch = Channel[shared Cell](1)
    ch.send(c)
    val f = func(k: Channel[shared Cell]) { val e = k.recv()
        spawn("t") { println("task {look(e)}") return 0 } }
    f(ch)
}''',
        '''go(cell)''', WRITES),
    'go_cond': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    if c.v == 0 { f(c) }
}''',
        '''go(cell)''', WRITES),
    'go_copy': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    val e = c
    f(e)
}''',
        '''go(cell)''', WRITES),
    'go_deeper': ('''func go1(c: shared Cell) { val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c) }
func go(c: shared Cell) {
    go1(c)
}''',
        '''go(cell)''', WRITES),
    'go_elem': ('''func go(h: [shared Cell]) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(h[0])
}''',
        '''go([cell])''', WRITES),
    'go_enum': ('''enum O { Has(shared Cell), No }
func go(c: shared Cell) {
    val f = func(o: O) { match o { O.Has(e) -> { spawn("t") { println("task {look(e)}") return 0 } } O.No -> { println("n") } } }
    f(O.Has(c))
}''',
        '''go(cell)''', WRITES),
    'go_field': ('''func go(h: Holder) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(h.c)
}''',
        '''go(Holder(cell))''', WRITES),
    'go_fn_param_fn': ('''func go(c: shared Cell) {
    val f = func(g: func(shared Cell) -> Void, d: shared Cell) { g(d) }
    f(func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }, c)
}''',
        '''go(cell)''', WRITES),
    'go_foreach': ('''func go(c: shared Cell) {
    [1].forEach(func(n: Int) { spawn("t") { println("task {look(c)}") return 0 } })
}''',
        '''go(cell)''', WRITES),
    'go_generic': ('''func app[T](f: func(T) -> Void, x: T) { f(x) }
func go(c: shared Cell) {
    app[shared Cell](func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }, c)
}''',
        '''go(cell)''', WRITES),
    'go_generic_obj': ('''object Bx[T] { val x: T }
func go(c: shared Cell) {
    val b = Bx[func(shared Cell) -> Void](func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } })
    b.x(c)
}''',
        '''go(cell)''', WRITES),
    'go_holderwrap': ('''func go(c: shared Cell) {
    val f = func(h: Holder) { val e = h.c
        spawn("t") { println("task {look(e)}") return 0 } }
    f(Holder(c))
}''',
        '''go(cell)''', WRITES),
    'go_immediate': ('''func go(c: shared Cell) {
    (func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } })(c)
}''',
        '''go(cell)''', WRITES),
    'go_inner_copy': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { val e = d
        spawn("t") { println("task {look(e)}") return 0 } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_inner_var': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { var e = shared Cell(3)
        e = d
        spawn("t") { println("task {look(e)}") return 0 } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_intask_wait': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { val t = spawn("o") { spawn("t") { println("task {look(d)}") return 0 }
            return 0 }
        await t }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_list': ('''func go(c: shared Cell) {
    val fs = [func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }]
    fs[0](c)
}''',
        '''go(cell)''', WRITES),
    'go_list_loop': ('''func go(c: shared Cell) {
    val fs = [func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }]
    for f in fs { f(c) }
}''',
        '''go(cell)''', WRITES),
    'go_listarg': ('''func go(c: shared Cell) {
    val f = func(xs: [shared Cell]) { for x in xs { spawn("t") { println("task {look(x)}") return 0 } } }
    f([c])
}''',
        '''go(cell)''', WRITES),
    'go_map': ('''func go(c: shared Cell) {
    var m = Map[Int, func(shared Cell) -> Void]()
    m.put(1, func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } })
    val f = m.get(1)
    if f != null { f(c) }
}''',
        '''go(cell)''', WRITES),
    'go_match_fn': ('''func go(c: shared Cell) {
    var f: func(shared Cell) -> Void = func(d: shared Cell) { println("e") }
    if c.v == 0 { f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_nested': ('''func go(c: shared Cell) {
    val f = func(e: shared Cell) { val g = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
        g(e) }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_optarg': ('''func go(c: shared Cell) {
    val f = func(o: shared Cell?) { if o != null { spawn("t") { println("task {look(o)}") return 0 } } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_rec': ('''func go(c: shared Cell, n: Int) {
    val f = func(d: shared Cell) { if n == 0 { spawn("t") { println("task {look(d)}") return 0 } } else { go(d, n - 1) } }
    f(c)
}''',
        '''go(cell, 3)''', WRITES),
    'go_result': ('''func mr() -> Result[func(shared Cell) -> Void, String] { return Result.Ok(func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }) }
func go(c: shared Cell) {
    val r = mr()
    match r { Result.Ok(f) -> { f(c) } Result.Err(e) -> { println("e") } }
}''',
        '''go(cell)''', WRITES),
    'go_ret_id': ('''func go(c: shared Cell) {
    val id = func(d: shared Cell) -> shared Cell { return d }
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(id(c))
}''',
        '''go(cell)''', WRITES),
    'go_ret_late': ('''func go(c: shared Cell) -> Task[Int] {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { println("task {look(d)}") return 0 }
        return t.take() }
    return f(c)
}''',
        '''val t = go(cell)''', WRITES),
    'go_second': ('''func go(c: shared Cell) {
    val f = func(n: Int, d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(1, c)
}''',
        '''go(cell)''', WRITES),
    'go_struct_lit_ret': ('''func pick() -> func(shared Cell) -> Void {
    val fs = [func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }]
    return fs[0]
}
func go(c: shared Cell) {
    val f = pick()
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_tuple': ('''func go(c: shared Cell) {
    val f = func(p: (shared Cell, Int)) { val (e, n) = p
        spawn("t") { println("task {look(e)}") return 0 } }
    f((c, 1))
}''',
        '''go(cell)''', WRITES),
    'go_two': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    val g = func(e: shared Cell) { f(e) }
    g(c)
}''',
        '''go(cell)''', WRITES),
    'go_var': ('''func go(c: shared Cell) {
    var f: func(shared Cell) -> Void = func(d: shared Cell) { println("n") }
    f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_weak': ('''func go(c: shared Cell) {
    val f = func(w: weak Cell) { val s = w.shared()
        if s != null { spawn("t") { println("task {look(s)}") return 0 } } }
    val k: weak Cell = c.weak()
    f(k)
}''',
        '''go(cell)''', WRITES),
    'go_writes': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { for k in range(20000) { d.bump() }
            return 0 } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'iface_fn': ('''interface Rn { func run(c: shared Cell) }
object Im impl Rn {
    func run(c: shared Cell) { val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
        f(c) }
}
func runit(r: Rn, c: shared Cell) { var q = r.copy()
    q.run(c) }''',
        '''var r: Rn = Im()
runit(r, cell)''', WRITES),
    'iface_go': ('''interface I { func go(c: shared Cell) }
object R impl I {
    func go(c: shared Cell) { val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
        f(c) }
}''',
        '''var r: I = R()
r.go(cell)''', WRITES),
    'iface_make': ('''interface Mk { func make() -> func(shared Cell) -> Void }
object Fac impl Mk {
    func make() -> func(shared Cell) -> Void { return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } } }
}''',
        '''var i: Mk = Fac()
val f = i.make()
f(cell)''', WRITES),
    'in_helper': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
func help(f: func(shared Cell) -> Void, c: shared Cell) { f(c) }''',
        '''val f = make()
help(f, cell)''', WRITES),
    'in_helper2': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
func help(c: shared Cell) { val f = make()
    f(c) }''',
        '''help(cell)''', WRITES),
    'in_helper3': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
func help(c: shared Cell) { make()(c) }''',
        '''help(cell)''', WRITES),
    'init_go': ('''object R {
    var n: Int
    init(c: shared Cell) { self.n = 1
        val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
        f(c) }
}''',
        '''val r = R(cell)
println("{r.n}")''', WRITES),
    'issue1': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
f(cell)''', WRITES),
    'issue2': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'late_write': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
val h = Holder(cell)
f(h.c)''', WRITES),
    'list': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val fs = [make()]
fs[0](cell)''', WRITES),
    'list_loop': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val fs = [make()]
for f in fs { f(cell) }''', WRITES),
    'loop_write': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''for i in range(2) { for k in range(20000) { cell.bump() }
    go(cell) }
println("x")''', ''),
    'make2': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
func make2() -> func(shared Cell) -> Void { return make() }''',
        '''val f = make2()
f(cell)''', WRITES),
    'make_callee': ('''func go0(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
func make() -> func(shared Cell) -> Void { return func(c: shared Cell) { go0(c) } }''',
        '''val f = make()
f(cell)''', WRITES),
    'make_captures': ('''func make(c: shared Cell) -> func() -> Void {
    return func() { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make(cell)
f()''', WRITES),
    'make_holder': ('''func make() -> func(Holder) -> Void {
    return func(h: Holder) { val c = h.c
        spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
f(Holder(cell))''', WRITES),
    'make_if': ('''func make5(b: Bool) -> func(shared Cell) -> Void {
    if b { return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } } }
    return func(c: shared Cell) { println("n") }
}''',
        '''val f = make5(true)
f(cell)''', WRITES),
    'make_list': ('''func make() -> func([shared Cell]) -> Void {
    return func(h: [shared Cell]) { for c in h { spawn("t") { println("task {look(c)}") return 0 } } }
}''',
        '''val f = make()
f([cell])''', WRITES),
    'make_local': ('''func make3() -> func(shared Cell) -> Void {
    val g = func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
    return g
}''',
        '''val f = make3()
f(cell)''', WRITES),
    'make_make': ('''func mm() -> func() -> func(shared Cell) -> Void {
    return func() -> func(shared Cell) -> Void { return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } } }
}''',
        '''val f = mm()()
f(cell)''', WRITES),
    'make_named': ('''func go0(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
func make4() -> func(shared Cell) -> Void { return go0 }''',
        '''val f = make4()
f(cell)''', WRITES),
    'map': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''var m = Map[String, func(shared Cell) -> Void]()
m.put("a", make())
val f = m.get("a")
if f != null { f(cell) }''', WRITES),
    'method_go': ('''object R {
    func go(c: shared Cell) { val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
        f(c) }
}''',
        '''R().go(cell)''', WRITES),
    'method_make': ('''object Fac {
    func make() -> func(shared Cell) -> Void { return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } } }
}''',
        '''val f = Fac().make()
f(cell)''', WRITES),
    'mutual': ('''func a(c: shared Cell, n: Int) { val f = func(d: shared Cell) { b(d, n) }
    f(c) }
func b(c: shared Cell, n: Int) { if n > 0 { a(c, n - 1) } else { val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
        f(c) } }''',
        '''a(cell, 3)''', WRITES),
    'obj_param': ('''object Bo { val f: func(shared Cell) -> Void }
func use(b: Bo, c: shared Cell) { b.f(c) }''',
        '''use(Bo(func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }), cell)''', WRITES),
    'obj_ret': ('''object Bo { val f: func(shared Cell) -> Void }
func mb() -> Bo { return Bo(func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }) }''',
        '''val b = mb()
b.f(cell)''', WRITES),
    'opt': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
object Bo { val f: func(shared Cell) -> Void }
func mo() -> Bo? { return Bo(make()) }''',
        '''val o = mo()
if o != null { o.f(cell) }''', WRITES),
    'own_ctor': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val h = Holder(cell)
val f = make()
f(Holder(cell).c)''', WRITES),
    'own_global': ('''var KEEP: [shared Cell] = []
func go(c: shared Cell) {
    KEEP.push(c)
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''go(shared Cell(1))
for k in range(20000) { val g = KEEP[0]
    g.bump() }''', WRITES),
    'own_holder': ('''func go(h: Holder) -> Holder {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(h.c)
    return h
}''',
        '''val h = go(Holder(shared Cell(1)))
for k in range(20000) { h.c.bump() }''', WRITES),
    'own_kept': ('''func mk(c: shared Cell) -> func(Int) -> shared Cell {
    return func(n: Int) -> shared Cell { spawn("t") { println("task {look(c)}") return 0 }
        return c }
}''',
        '''val f = mk(shared Cell(1))
val cell2 = f(1)
for k in range(20000) { cell2.bump() }''', WRITES),
    'own_list': ('''object Ls {
    var l: [shared Cell]
    init() { self.l = [] }
}
func go(c: shared Cell, xs: shared Ls) {
    xs.l.push(c)
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''val xs = shared Ls()
go(shared Cell(1), xs)
for k in range(20000) { xs.l[0].bump() }''', WRITES),
    'own_made_by_call': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}
func same(c: shared Cell) -> shared Cell { return c }''',
        '''go(same(cell))''', WRITES),
    'own_nested_new': ('''func go(h: Holder) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(h.c)
}''',
        '''go(Holder(cell))''', WRITES),
    'own_ret': ('''func go(c: shared Cell) -> shared Cell {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
    return c
}''',
        '''val d = go(shared Cell(1))
for k in range(20000) { d.bump() }''', WRITES),
    'parallel_ret': ('''func make() -> func(shared Cell) -> Task[Int] {
    return func(c: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(c)
            println("task {r}")
            return 0 }
        return t.take() }
}''',
        '''val f = make()
val t = f(cell)''', WRITES),
    'partial': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
val g = func() { f(cell) }
g()''', WRITES),
    'svc': ('''object Sv {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init() { self.c = shared Cell(0)
        self.f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}''',
        '''var s = Sv()
s.start()
for k in range(20000) { s.hit() }''', WRITES),
    'svc_direct': ('''object Sv {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init() { self.c = shared Cell(0)
        self.f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}''',
        '''var s = Sv()
s.start()
for k in range(20000) { s.c.v += 1 }''', WRITES),
    'svc_factory': ('''object Sv {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init() { self.c = shared Cell(0)
        self.f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}
func nw() -> Sv { return Sv() }''',
        '''var s = nw()
s.start()
for k in range(20000) { s.hit() }''', WRITES),
    'svc_list': ('''object Sv {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init() { self.c = shared Cell(0)
        self.f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}''',
        '''var ss = [Sv()]
ss[0].start()
for k in range(20000) { ss[0].hit() }''', WRITES),
    'svc_make': ('''object Sv {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init() { self.c = shared Cell(0)
        self.f = make() }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}
func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''var s = Sv()
s.start()
for k in range(20000) { s.hit() }''', WRITES),
    'svc_shared': ('''object Sv {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init() { self.c = shared Cell(0)
        self.f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}''',
        '''val s = shared Sv()
val r = s
s.start()
for k in range(20000) { r.hit() }''', WRITES),
    'svc_two_same': ('''object S2 {
    var c: shared Cell
    var f: func(shared Cell) -> Void
    init(c: shared Cell) { self.c = c
        self.f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } } }
    func start() { self.f(self.c) }
    func hit() { self.c.bump() }
}''',
        '''val c = shared Cell(0)
var a = S2(c)
var b = S2(c)
a.start()
for k in range(20000) { b.hit() }''', WRITES),
    'tuple': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val p = (make(), 1)
val (f, n) = p
f(cell)''', WRITES),
    'var': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''var f: func(shared Cell) -> Void = func(c: shared Cell) { println("q") }
f = make()
f(cell)''', WRITES),
    'write_fn': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}
func w(c: shared Cell) { c.v = 5 }''',
        '''val f = make()
f(cell)
for k in range(100) { w(cell) }''', ''),
    'write_in_lambda': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''val w = func() { for k in range(20000) { cell.bump() } }
go(cell)
w()
println("x")''', ''),
    'go_parallel': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    for i in range(2) parallel { f(c) }
}''',
        '''go(cell)''', WRITES),
}

# A handle that ends without an `await` counts as detaching its task (manual
# 6.9.8), although it waits for the task when the program runs.
BY_RULE = {
    'go_await_other': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { val t = spawn("t") { println("task {look(d)}") return 0 }
        val u = spawn("u") { return 1 }
        await u }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_await_some': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { val t = spawn("t") { println("task {look(d)}") return 0 }
        if d.v == 99 { await t } }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_early': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) -> Int { val t = spawn("t") { println("task {look(d)}") return 0 }
        if d.v == 0 { return 1 }
        await t
        return 2 }
    val n = f(c)
}''',
        '''go(cell)''', WRITES),
    'go_ret_drop': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { println("task {look(d)}") return 0 }
        return t.take() }
    val t = f(c)
}''',
        '''go(cell)''', WRITES),
    'go_ret_list': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { println("task {look(d)}") return 0 }
        return t.take() }
    var ts: [Task[Int]] = []
    ts.push(f(c))
    ts.push(f(c))
    val t = ts.pop()
    if t != null { await t }
}''',
        '''go(cell)''', WRITES),
    'go_ret_two': ('''func go(c: shared Cell) -> Task[Int] {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { println("task {look(d)}") return 0 }
        return t.take() }
    val a = f(c)
    return f(c)
}''',
        '''val t = go(cell)
await t''', WRITES),
}

# Correct programs that are refused today (#3782; the ones with a lambda or a
# handle given to a named function are older). A cell that starts to pass moves
# to CORRECT.
REFUSED = {
    'before': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''for k in range(3) { cell.bump() }
val f = make()
f(cell)
println("d")''', ''),
    'go_ret_await': ('''func go(c: shared Cell) -> Task[Int] {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
            println("task {r}")
            return 0 }
        return t.take() }
    return f(c)
}''',
        '''val t = go(cell)
await t''', WRITES),
    'nw_direct': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''make()(cell)
println("d")''', ''),
    'nw_made': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
f(cell)
println("d")''', ''),
    'nw_two_calls': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
f(cell)
f(cell)
println("d")''', ''),
    'read_only': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
f(cell)
println("{cell.v}")''', ''),
    'ret_await': ('''func make() -> func(shared Cell) -> Task[Int] {
    return func(c: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(c)
            println("task {r}")
            return 0 }
        return t.take() }
}''',
        '''val f = make()
val t = f(cell)
await t''', WRITES),
    'await_in_go': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
            println("task {r}")
            return 0 }
        return t.take() }
    val t = f(c)
    await t
}''',
        '''go(cell)''', WRITES),
    'ret_go': ('''func go(c: shared Cell) -> Task[Int] {
    val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
            println("task {r}")
            return 0 }
        return t.take() }
    val t = f(c)
    return t.take()
}''',
        '''val t = go(cell)
await t''', WRITES),
    'ret_made': ('''func make() -> func(shared Cell) -> Task[Int] { return func(c: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(c)
            println("task {r}")
            return 0 }
        return t.take() } }''',
        '''val f = make()
val t = f(cell)
await t''', WRITES),
    'ret_made_nw': ('''func make() -> func(shared Cell) -> Task[Int] { return func(c: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(c)
            println("task {r}")
            return 0 }
        return t.take() } }''',
        '''val f = make()
val t = f(cell)
await t
println("d")''', ''),
    'nw_captured': ('''func mk(c: shared Cell) -> func() -> Void { return func() { spawn("t") { println("task {look(c)}") return 0 } } }''',
        '''val f = mk(cell)
f()
println("d")''', ''),
    'nw_handed': ('''func apply(f: func(shared Cell) -> Void, c: shared Cell) { f(c) }''',
        '''apply(func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }, cell)
println("d")''', ''),
    'nw_handed_named': ('''func apply(f: func(shared Cell) -> Void, c: shared Cell) { f(c) }''',
        '''val f = func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
apply(f, cell)
println("d")''', ''),
    'ret_local': ('',
        '''val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
        println("task {r}")
        return 0 }
    return t.take() }
val t = f(cell)
await t''', WRITES),
    'ret_named': ('''func go(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
        println("task {r}")
        return 0 }
    return t.take() }''',
        '''val t = go(cell)
await t''', WRITES),
}

# The same shapes with nothing to race on.
CORRECT = {
    'await_in_lambda': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { val t = spawn("t") { println("task {look(c)}") return 0 }
        await t }
}''',
        '''val f = make()
f(cell)''', WRITES),
    'go_await': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { val t = spawn("t") { println("task {look(d)}") return 0 }
        await t }
    f(c)
}''',
        '''go(cell)''', WRITES),
    'go_own': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''go(shared Cell(1))''', WRITES),
    'go_read_only': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''go(cell)
println("{cell.v}")''', ''),
    'go_unused': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
println("x")''', WRITES),
    'no_task': ('''func make() -> func(shared Cell) -> Void { return func(c: shared Cell) { println("{c.v}") } }''',
        '''val f = make()
f(cell)''', WRITES),
    'nw_go': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''go(cell)
println("d")''', ''),
    'nw_local': ('',
        '''val f = func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
f(cell)
println("d")''', ''),
    'nw_named': ('''func go(c: shared Cell) {
    val f = func(d: shared Cell) { spawn("t") { println("task {look(d)}") return 0 } }
    f(c)
}''',
        '''val f = go
f(cell)
println("d")''', ''),
    'other_lambda': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = func(c: shared Cell) { c.v = 1 }
f(cell)''', WRITES),
    'own_object': ('''func make() -> func(shared Cell) -> Void {
    return func(c: shared Cell) { spawn("t") { println("task {look(c)}") return 0 } }
}''',
        '''val f = make()
f(shared Cell(1))''', WRITES),
    'ret_local_nw': ('',
        '''val f = func(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
        println("task {r}")
        return 0 }
    return t.take() }
val t = f(cell)
await t
println("d")''', ''),
    'ret_named_val': ('''func go(d: shared Cell) -> Task[Int] { val t = spawn("t") { val r = look(d)
        println("task {r}")
        return 0 }
    return t.take() }''',
        '''val f = go
val t = f(cell)
await t''', WRITES),
}


def cells():
    for want, table in (('reject', RACES), ('reject', BY_RULE), ('reject', REFUSED), ('accept', CORRECT)):
        for name, (decls, body, after) in table.items():
            text = PRELUDE + (decls + '\n' if decls else '')
            text += '//iron:borrow\nfunc main() {\nval cell = shared Cell(0)\n' + body + '\n' + after + '\n}\n'
            yield want, name, text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory(prefix='function_value_task_') as tmp:
        where = a.keep or tmp
        os.makedirs(where, exist_ok=True)
        jobs = []
        for want, name, text in cells():
            if a.k not in f'{want}.{name}':
                continue
            path = os.path.join(where, f'{want}.{name}.iron')
            with open(path, 'w') as f:
                f.write(text)
            jobs += [(want, name, path, mode) for mode in ('', 'on', 'strict')]

        def one(job):
            want, name, path, mode = job
            cmd = [ironc, 'check', path] + ([f'--borrow-check={mode}'] if mode else [])
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            codes = sorted({l[6:11] for l in (r.stdout + r.stderr).split('\n') if l.startswith('error[')})
            ok = r.returncode == 0 if want == 'accept' else r.returncode != 0 and codes == ['E0379']
            return ok, f'{want} {name} [{mode or "marked"}]: {",".join(codes) or f"exit {r.returncode}"}'
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            res = list(ex.map(one, jobs))
    bad = [text for ok, text in res if not ok]
    for text in bad:
        print('FAIL', text)
    print(f'function_value_task_matrix{"" if bad or not res else " OK"}: '
          f'{len(res) - len(bad)} of {len(res)} answers as expected')
    return 1 if bad or not res else 0


if __name__ == '__main__':
    sys.exit(main())
