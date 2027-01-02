#!/usr/bin/env python3
"""The turns of a parallel `for` are followed through a checked pointer (#4354, #4364).

A `*T` parameter, and a `val` that is given the address of a variable or of a field, is a name
of the place it leads to: who reads through it finds what lies there then. One that a function
returns, or that lies in a field, a list, a map, an enum or a `var`, leads there too. Each cell is a loop
of four turns that writes one page of a global list, and the number of the page is read through
a pointer:

    place    what the pointer leads to (a variable, a field, behind a handle, an element, ..)
    body     how it is read (a field, a method, another name, another call, a lambda, a task, ..)
    call     a function value in a list, a name, a field, or no call at all
    change   the page is the turn's own or one for all, from the start or only after something
             else was put there: before the call, by a later argument, or while the call runs

The oracle is the program itself: all loops are built once without `parallel`, and each turn
prints the pages it writes. Two turns that write one page are a race, which is refused with
E0380 or E0379 with the checker off and on; the other loops are correct, and accepted with it
off. The programs of ENDED
read through a pointer to a name of a block that is done: they stop there, and write no page.

  turn_pointer_matrix.py IRONC [--only TEXT] [--part K/N] [--verdicts]
"""
import argparse
import concurrent.futures
import itertools
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import atomic
object Page {
    var n: Int
    init(n: Int) { self.n = n }
}
val pages: [shared Page] = [shared Page(0), shared Page(1), shared Page(2), shared Page(3)]
interface Shown { readonly func num() -> Int }
object Leg {
    var k: Int
    init(k: Int) { self.k = k }
}
object Cell impl Shown {
    var n: Int
    var leg: Leg
    init(n: Int) {
        self.n = n
        self.leg = Leg(n)
    }
    readonly func num() -> Int { return self.n }
    func run(f: func(*Cell, Int) -> Int) -> Int { return f(self, 0) }
    func late(f: func(*Cell, Int) -> Int, u: Int) -> Int { return f(self, 0) }
    func named(u: Int) -> Int {
        val q: *Cell = self
        return q.n
    }
    func during(put: func() -> Int) -> Int {
        val u = put()
        return self.n
    }
    func is_it(p: *Cell) -> Bool {
        val q: *Cell = self
        return p == q
    }
    func my_leg() -> *Leg { return self.leg }
    func my_leg_named() -> *Leg {
        val q: *Leg = self.leg
        return through_leg(q)
    }
    func my_leg_late(put: func() -> Int) -> *Leg {
        val q: *Leg = self.leg
        val u = put()
        return q
    }
    readonly func reads_it(p: *Cell) -> Bool {
        val q: *Cell = self
        return p == q
    }
    func has_it(p: *Int) -> Bool {
        val q: *Int = self.n
        return p == q
    }
}
object Outer {
    var c: Cell
    init(n: Int) { self.c = Cell(n) }
    func cell() -> *Cell { return self.c }
    func deep_leg() -> *Leg { return self.c.my_leg() }
    func keep() -> Keep { return Keep(self.c) }
    func put_in(var l: Late) { l.p = self.c }
}
object Deep {
    var o: Outer
    init(n: Int) { self.o = Outer(n) }
}
nocopy object Only {
    var c: Cell
    init(n: Int) { self.c = Cell(n) }
    func cell() -> *Cell { return self.c }
    func is_it(p: *Only) -> Bool {
        val q: *Only = self
        return p == q
    }
    readonly func reads_it(p: *Only) -> Bool {
        val q: *Only = self
        return p == q
    }
}
object Keep {
    val p: *Cell
    init(p: *Cell) { self.p = p }
}
object Late {
    var p: ?*Cell
    init() { self.p = null }
}
enum Has { One(*Cell), None }
interface Num { readonly func num() -> Int }
object KeepNum impl Num {
    val p: *Cell
    init(p: *Cell) { self.p = p }
    readonly func num() -> Int { return self.p.n }
}
object Link {
    val p: *Cell
    val next: ?*Link
    init(p: *Cell, next: ?*Link) {
        self.p = p
        self.next = next
    }
}
object Named {
    val f: func(*Cell, Int) -> Int
    init(f: func(*Cell, Int) -> Int) { self.f = f }
}
object Selfish {
    var c: Cell
    var p: ?*Cell
    init(n: Int) {
        self.c = Cell(n)
        self.p = null
    }
    func aim() { self.p = self.c }
    func at_it() -> Int {
        val q = self.p
        if q == null { return 0 }
        return q.n
    }
}
func through_leg(p: *Leg) -> *Leg { return p }
func reads_p(p: *Cell) -> func() -> Int { return func() -> Int { return p.n } }
func reads_part(p: *Cell) -> func() -> Int { return func() -> Int { return p.leg.k } }
func reads_named(p: *Cell) -> func() -> Int {
    val q: *Cell = p
    return func() -> Int { return q.n }
}
func reads_kept(p: *Cell) -> func() -> Int {
    val w = Keep(p)
    return func() -> Int { return w.p.n }
}
func gives_p(p: *Cell) -> func() -> *Cell { return func() -> *Cell { return p } }
func hit(n: Int) -> Int {
    val p = pages[n]
    p.n += 1
    HIT
    return n
}
func set_c(var x: Cell, to: Int) -> Int {
    x = Cell(to)
    return 0
}
func set_n(var x: Cell, to: Int) -> Int {
    x.n = to
    x.leg.k = to
    return 0
}
func pick_cell(n: Int) -> Cell? { return Cell(n) }
func same(p: *Cell, q: *Cell) -> Bool { return p == q }
func look(p: *Cell) -> Int { return p.n }
func look_leg(p: *Leg) -> Int { return p.k }
func maybe(p: ?*Cell) -> Int {
    if p == null { return 0 }
    return p.n
}
func text(p: *Int) -> String { return "{p}" }
func at_text(s: String) -> Int {
    if s == "0" { return 0 }
    if s == "1" { return 1 }
    if s == "2" { return 2 }
    return 3
}
func again(f: func(*Cell, Int) -> Int, p: *Cell) -> Int { return f(p, 0) }
func b_look(p: *Cell, z: Int) -> Int { return p.n }
func through(p: *Cell) -> *Cell { return p }
func second(p: *Cell, q: *Cell, y: Bool) -> *Cell {
    if y { return q }
    return p
}
func if_any(p: *Cell, y: Bool) -> ?*Cell {
    if y { return p }
    return null
}
func wrapped(p: *Cell) -> Keep { return Keep(p) }
func ok_of(p: *Cell) -> Result[*Cell, String] { return Result.Ok(p) }
func tried(p: *Cell) -> Result[*Cell, String] {
    val q = try ok_of(p)
    return Result.Ok(q)
}
func of_result(p: *Cell) -> ?*Cell {
    match tried(p) {
        Result.Ok(q) -> { return q }
        Result.Err(e) -> { return null }
    }
}
func swap(var a: Late, var b: Late) {
    val p = a.p
    a.p = b.p
    b.p = p
}
func last_of(p: *Link) -> Int {
    val q = p.next
    if q != null { return last_of(q) }
    return p.p.n
}
func keep_n(k: Keep) -> Int { return k.p.n }
func late_n(l: Late) -> Int {
    val q = l.p
    if q == null { return 0 }
    return q.n
}
func in_late(var l: Late, p: *Cell) { l.p = p }
'''
# How the page is read through `p`, a `*Cell`: what runs before, and the number.
BODIES = {
    'field': ('', 'p.n'),
    'part': ('', 'p.leg.k'),
    'method': ('', 'p.num()'),
    'name': ('val q: *Cell = p', 'q.n'),
    'name_plain': ('val q = p', 'q.n'),
    'name_part': ('val q: *Leg = p.leg', 'q.k'),
    'copied_part': ('val q = p.leg', 'q.k'),
    'call': ('', 'look(p)'),
    'call_part': ('', 'look_leg(p.leg)'),
    'call_value': ('val fs = [b_look]', 'fs[0](p, 0)'),
    'call_given': ('', 'again(b_look, p)'),
    'nullable': ('', 'maybe(p)'),
    'text': ('', 'at_text(text(p.n))'),
    'lambda': ('val g = func() -> Int { return p.n }', 'g()'),
    'task': ('val h = spawn("t") { return p.n }', 'await h'),
    'if_same': ('val q: *Cell = p\n    if p != q { return 0 }', 'p.n'),
    'loop': ('var s = 0\n    for k in range(3) { s += p.n }', 's / 3'),
    'long_loop': ('var s = 0\n    for k in range(300) { s += p.n }', 's / 300'),
    'returned': ('', 'through(p).n'),
    'returned_twice': ('val q = through(through(p))', 'q.leg.k'),
    'returned_method': ('', 'through(p).num()'),
    'returned_given': ('', 'look(through(p))'),
    'returned_part': ('val q: *Leg = through(p).leg', 'q.k'),
    'returned_same': ('if through(p) != p { return 0 }', 'p.n'),
    'returned_null': ('if if_any(p, false) != null { return 0 }', 'p.n'),
    'returned_any': ('val q = if_any(p, true)\n    if q == null { return 0 }', 'q.n'),
    'returned_one': ('val o = Cell(9)', 'second(o, p, true).n'),
    'returned_value': ('val fs = [through]', 'fs[0](p).n'),
    'stored': ('val w = Keep(p)', 'w.p.n'),
    'stored_given': ('', 'keep_n(Keep(p))'),
    'stored_returned': ('', 'wrapped(p).p.n'),
    'stored_copied': ('val w = Keep(p)\n    val v = w.copy()', 'v.p.n'),
    'stored_handle': ('val w = shared Keep(p)', 'w.p.n'),
    'stored_in_list': ('val w = [Keep(p), Keep(p)]', 'w[1].p.n'),
    'stored_late': ('var w = Late()\n    w.p = p\n    val q = w.p\n    if q == null { return 0 }', 'q.n'),
    'stored_by_call': ('var w = Late()\n    in_late(w, p)\n    val q = w.p\n    if q == null { return 0 }', 'q.n'),
    'stored_lambda': ('val w = Keep(p)\n    val g = func() -> Int { return w.p.n }', 'g()'),
    'stored_task': ('val w = Keep(p)\n    val h = spawn("t") { return w.p.n }', 'await h'),
    'stored_loop': ('val w = Keep(p)\n    var s = 0\n    for k in range(300) { s += w.p.n }', 's / 300'),
    'in_list': ('val ps: [*Cell] = [p]', 'ps[0].n'),
    'in_list_set': ('val o = Cell(9)\n    var ps: [*Cell] = [o, o]\n    ps[1] = p', 'ps[1].n'),
    'in_list_pushed': ('var ps: [*Cell] = []\n    ps.push(p)', 'ps[0].n'),
    'in_list_loop': ('val ps: [*Cell] = [p, p]\n    var s = 0\n    for q in ps { s += q.n }', 's / 2'),
    'in_list_get': ('val ps: [*Cell] = [p]\n    val q = ps.get(0)\n    if q == null { return 0 }', 'q.n'),
    'in_array': ('val ps: [*Cell; 2] = [p, p]', 'ps[1].n'),
    'in_map': ('var m = Map[Int, *Cell]()\n    m.put(1, p)\n    val q = m.get(1)\n    if q == null { return 0 }', 'q.n'),
    'in_tuple': ('val (q, u) = (through(p), 1)', 'q.n'),
    'in_enum': ('var s = 0\n    val e = Has.One(p)\n    match e {\n        Has.One(q) -> { s = q.n }\n        Has.None -> { }\n    }', 's'),
    'in_var': ('val o = Cell(9)\n    var q: *Cell = o\n    q = p', 'q.n'),
    'in_result': ('val q = of_result(p)\n    if q == null { return 0 }', 'q.n'),
    'in_channel': ('val ch = Channel[*Cell](1)\n    ch.send(p)\n    val q = ch.recv()\n    if q == null { return 0 }', 'q.n'),
    'in_interface': ('val w: Num = KeepNum(p)', 'w.num()'),
    'mapped': ('val ps: [*Cell] = [p]\n    val ns = ps.map(func(q: *Cell) -> Int { return q.n })', 'ns[0]'),
    'swapped': ('val o = Cell(9)\n    var w = Late()\n    var v = Late()\n    w.p = o\n    v.p = p\n    swap(w, v)\n    val q = w.p\n    if q == null { return 0 }', 'q.n'),
    'chained': ('val n1 = Link(p, null)\n    val n2 = Link(p, n1)', 'last_of(n2)'),
    'from_task': ('val h = spawn("t") { return through(p) }\n    val q = await h', 'q.n'),
}
for _b, (_first, _read) in BODIES.items():
    HEAD += 'func b_%s(p: *Cell, z: Int) -> Int {\n    %s\n    return hit(%s)\n}\n' % (_b, _first, _read)
    HEAD += 'func w_%s(p: *Cell, z: func() -> Int) -> Int {\n    val a = z()\n    %s\n    return hit(%s)\n}\n' % (_b, _first, _read)
# One that is changed after the name was made.
LATE = {
    'late_name': ('val q: *Cell = p\n    val a = z()', 'q.n'),
    'late_part': ('val q: *Leg = p.leg\n    val a = z()', 'q.k'),
    'late_copy': ('val q = p.leg\n    val a = z()', 'q.k'),
    'late_read': ('val q = p.n\n    val a = z()', 'q'),
    'late_returned': ('val q = through(p)\n    val a = z()', 'q.n'),
    'late_stored': ('val w = Keep(p)\n    val a = z()', 'w.p.n'),
    'late_listed': ('val ps: [*Cell] = [p]\n    val a = z()', 'ps[0].n'),
    'late_returned_part': ('val w = Keep(p)\n    val q: *Leg = w.p.leg\n    val a = z()', 'q.k'),
}
for _b, (_first, _read) in LATE.items():
    HEAD += 'func w_%s(p: *Cell, z: func() -> Int) -> Int {\n    %s\n    return hit(%s)\n}\n' % (_b, _first, _read)

# What the pointer leads to: the line that makes it, its name, and whether all of it can be put
# in by `set_c` in one line.
PLACES = {
    'var': ('var o = Cell(%s)', 'o'),
    'field': ('var o = Outer(%s)', 'o.c'),
    'deep': ('var o = Deep(%s)', 'o.o.c'),
    'handle': ('val o = shared Outer(%s)', 'o.c'),
    'nocopy': ('var o = Only(%s)', 'o.c'),
    'list': ('var o = [Cell(%s), Cell(0)]', 'o[0]'),
    'list_field': ('var o = [Outer(%s), Outer(0)]', 'o[0].c'),
    'array': ('var o: [Cell; 2] = [Cell(%s), Cell(0)]', 'o[0]'),
    'narrowed': ('val o: Cell? = pick_cell(%s)\n        if o != null {', 'o'),
}
CHANGES = {'to_own': ('0', 'i'), 'to_one': ('i', '0'), 'own': ('i', None), 'one': ('0', None)}
CALLS = {
    'element': ('val fs = [b_%s]', 'fs[0](%s, %s)'),
    'name': ('val fs = [b_%s]\n        val f = fs[0]', 'f(%s, %s)'),
    'field': ('val w = Named(b_%s)', 'w.f(%s, %s)'),
    'direct': ('', 'b_%s(%%s, %%s)'),
}

def cells():
    for (body, place, call, change) in itertools.product(BODIES, PLACES, CALLS, CHANGES):
        # All the ways to read by one place, and all the places by one way to read.
        if place != 'var' and body not in ('field', 'name', 'call', 'name_part', 'lambda') and not (call == 'element' and place == 'field'):
            continue
        line, name = PLACES[place]
        at_first, to = CHANGES[change]
        before, text = CALLS[call]
        before = before % body if before else ''
        text = text % body if call == 'direct' else text
        start = line % at_first
        for when in ('before', 'after', 'argument') if to else ('never',):
            if to and place == 'narrowed':   # (a `val`)
                continue
            sets = [] if not to or when == 'argument' else ['val s = set_%s(%s, %s)' % ('c' if call != 'name' else 'n', name, to)]
            given = 'set_c(%s, %s)' % (name, to) if when == 'argument' else '0'
            if when == 'argument' and place in ('list', 'list_field', 'narrowed'):
                continue
            made = 'val z = ' + text % (name, given)
            lines = [start, before] + (sets + [made] if when == 'before' else [made] + sets)
            yield '%s-%s-%s-%s-%s' % (place, body, call, change, when), lines + (['}'] if place == 'narrowed' else [])
    # Something else is put there while the call runs, by a lambda that has the variable.
    for (body, place, change, whole) in itertools.product(list(BODIES) + list(LATE), ('var', 'field', 'deep', 'handle'), CHANGES, (False, True)):
        at_first, to = CHANGES[change]
        if place != 'var' and body not in ('field', 'name', 'call') and body not in LATE:
            continue
        if whole and place == 'var':
            continue
        line, name = PLACES[place]
        if whole and place == 'handle':   # the object that the pointer leads to is the old one
            line = line.replace('val', 'var')
        # `whole`: what it is a part of is replaced
        new = {'field': 'o = Outer(%s)', 'deep': 'o.o = Outer(%s)', 'handle': 'o = shared Outer(%s)'}.get(place, '') if whole else name + ' = Cell(%s)'
        does = new % to if to else 'val u = 0'
        yield 'during-%s-%s-%s-%s' % (place, body, change, 'whole' if whole else 'there'), [
            line % at_first, 'val keep = %s' % ('o' if place == 'handle' else '0'), 'val fs = [w_%s]' % body,
            'val put = func() -> Int {\n            %s\n            return 0\n        }' % does, 'val z = fs[0](%s, put)' % name]
    # A pointer that is made in the turn itself.
    for (place, change) in itertools.product(('var', 'field', 'deep', 'handle', 'nocopy', 'array'), CHANGES):
        line, name = PLACES[place]
        at_first, to = CHANGES[change]
        for (kind, read), when in itertools.product({'read': 'hit(q.n)', 'method': 'hit(q.num())', 'given': 'fs[0](q, 0)', 'given_part': 'fs[0](q, hit(q.leg.k) * 0)'}.items(), ('before', 'after') if to else ('never',)):
            sets = ['val s = set_c(%s, %s)' % (name, to)] if to else []
            lines = [line % at_first, 'val fs = [b_field]', 'val q: *Cell = ' + name]
            yield 'local-%s-%s-%s-%s' % (place, kind, change, when), lines + (sets + ['val z = ' + read] if when != 'after' else ['val z = ' + read] + sets)
    for change in CHANGES:
        at_first, to = CHANGES[change]
        sets = ['val s = set_c(o, %s)' % to] if to else []
        yield 'self-%s' % change, ['var o = Cell(%s)' % at_first] + sets + ['val z = o.run(b_field)']
        if to:
            yield 'self_late-%s' % change, ['var o = Cell(%s)' % at_first, 'val z = o.late(b_field, set_c(o, %s))' % to]
            yield 'self_named-%s' % change, ['var o = Outer(%s)' % at_first, 'val z = hit(o.c.named(set_c(o.c, %s)))' % to]
            yield 'self_during-%s' % change, ['var o = Cell(%s)' % at_first, 'val put = func() -> Int {\n            o = Cell(%s)\n            return 0\n        }' % to, 'val z = hit(o.during(put))']
        # A pointer to a part of `self` that leaves the method, and one that a lambda of another function has.
        for kind, (line, makes, sets_, reads) in LEAVES.items():
            sets = [sets_ % to] if to else []
            for when in ('before', 'after') if to else ('never',):
                name = 'leaves-%s-%s-%s' % (kind, change, when)
                yield name, [line % at_first] + (sets if when == 'before' else []) + makes + (sets if when == 'after' else []) + ['val fs = [hit]', 'val z = fs[0](%s)' % reads]
        # A task that reads through the pointer after the turn changed what it leads to.
        yield 'waits-%s' % change, ['val f = AtomicInt.new(0)', 'var o = Cell(%s)' % at_first, 'val q: *Cell = o',
                                    'val h = spawn("w") {\n            while f.get() == 0 { }\n            val z = hit(q.n)\n        }',
                                    'o.n = %s' % (to or at_first), 'f.set(1)', 'await h']
        yield 'nested-%s' % change, ['var o: [[Cell; 2]; 2] = [[Cell(0), Cell(0)], [Cell(0), Cell(%s)]]' % at_first, 'val fs = [b_field]', 'val q: *Cell = o[1][1]'] + (
            ['o[1] = [Cell(0), Cell(%s)]' % to] if to else []) + ['val z = fs[0](q, 0)']
        yield 'two-%s' % change, ['var o = Cell(%s)' % at_first, 'var u = Cell(1)'] + sets + ['val z = if_two(o, u)']
        yield 'null-%s' % change, ['var o = Cell(%s)' % at_first, 'val fs: [func(?*Cell, Int) -> Int] = [b_null]'] + sets + ['val z = fs[0](null, o.n)']
        yield 'shown-%s' % change, ['var o: Shown = Cell(%s)' % at_first, 'val fs = [b_shown]'] + (['o = Cell(%s)' % to] if to else []) + ['val z = fs[0](o)']
        yield 'rounds-%s' % change, ['val fs = [b_field]', 'for k in range(2) {\n            val o = Cell(%s * k)\n            val q: *Cell = o\n            if k == 1 { val z = fs[0](q, 0) }\n        }' % (to or at_first)]
        yield 'changed_in_loop-%s' % change, ['var o = Cell(%s)' % at_first, 'val q: *Cell = o', 'for k in range(200) {\n            o.n = %s\n            if k == 150 { val z = hit(q.n) }\n        }' % (to or at_first)]
        yield 'counted_in_loop-%s' % change, ['var o = Cell(%s)' % at_first, 'val q: *Cell = o', 'var t = 0', 'for k in range(200) {\n            o.n = k\n            if q.n == 150 { val z = hit(%s) }\n        }' % (to or at_first)]


    # Are two pointers equal? What says so is where the value lies, which may be a copy or the same.
    for (kind, (lines, asks)), equal in itertools.product(EQUAL.items(), (False, True)):
        yes = ('j = 0' if equal else 'j = i')
        yield 'equal-%s-%s' % (kind, 'one' if equal else 'own'), lines + ['var j = %s' % ('i' if equal else '0'), 'if %s { %s }' % (asks, yes), 'val z = hit(j)']


LEAVES = {
    'part': ('var o = Cell(%s)', ['val q = o.my_leg()'], 'o = Cell(%s)', 'q.k'),
    'named': ('var o = Cell(%s)', ['val q = o.my_leg_named()'], 'o = Cell(%s)', 'q.k'),
    'part_set': ('var o = Cell(%s)', ['val q = o.my_leg()'], 'o.leg.k = %s', 'q.k'),
    'field': ('var o = Outer(%s)', ['val q = o.c.my_leg()'], 'o.c = Cell(%s)', 'q.k'),
    'whole': ('var o = Outer(%s)', ['val q = o.cell()'], 'o = Outer(%s)', 'q.n'),
    'twice': ('var o = Outer(%s)', ['val q = o.deep_leg()'], 'o = Outer(%s)', 'q.k'),
    'handle': ('val o = shared Outer(%s)', ['val q = o.cell()'], 'o.c = Cell(%s)', 'q.n'),
    'handle_twice': ('val o = shared Outer(%s)', ['val q = o.deep_leg()'], 'o.c = Cell(%s)', 'q.k'),
    'handle_new': ('var o = shared Outer(%s)\n        val keep = o', ['val q = o.cell()'], 'o = shared Outer(%s)', 'q.n'),
    'nocopy': ('var o = Only(%s)', ['val q = o.cell()'], 'o.c = Cell(%s)', 'q.n'),
    'array': ('var o: [Cell; 2] = [Cell(9), Cell(%s)]', ['val q = o[1].my_leg()'], 'o[1] = Cell(%s)', 'q.k'),
    'kept': ('var o = Outer(%s)', ['val w = o.keep()'], 'o.c = Cell(%s)', 'w.p.n'),
    'put': ('var o = Outer(%s)', ['var w = Late()', 'o.put_in(w)'], 'o.c = Cell(%s)', 'late_n(w)'),
    'aimed': ('var o = Selfish(%s)', ['o.aim()'], 'o.c = Cell(%s)', 'o.at_it()'),
    'lambda': ('var o = Cell(%s)', ['val g = reads_p(o)'], 'o = Cell(%s)', 'g()'),
    'lambda_part': ('var o = Outer(%s)', ['val g = reads_part(o.c)'], 'o = Outer(%s)', 'g()'),
    'lambda_named': ('var o = Cell(%s)', ['val g = reads_named(o)'], 'o.n = %s', 'g()'),
    'lambda_kept': ('var o = Cell(%s)', ['val g = reads_kept(o)'], 'o = Cell(%s)', 'g()'),
    'lambda_gives': ('var o = Cell(%s)', ['val g = gives_p(o)'], 'o = Cell(%s)', 'g().n'),
}
EQUAL = {
    'name': (['val o = Cell(1)', 'val p: *Cell = o', 'val q = p'], 'p == q'),
    'two': (['val o = Cell(1)', 'val u = Cell(1)', 'val p: *Cell = o', 'val q: *Cell = u'], 'p != q'),
    'part': (['val o = Outer(1)', 'val p: *Cell = o.c', 'val q: *Cell = o.c'], 'p == q'),
    'captured': (['val o = Cell(1)', 'val q: *Cell = o', 'val g = func() -> Bool {\n            val p: *Cell = o\n            return p != q\n        }'], 'g()'),
    'task': (['val o = Cell(1)', 'val q: *Cell = o', 'val h = spawn("t") {\n            val p: *Cell = o\n            return p != q\n        }', 'val g = await h'], 'g'),
    'self': (['var o = Cell(1)'], 'o.is_it(o)'),
    'self_other': (['var o = Cell(1)', 'var u = Cell(1)'], 'not o.is_it(u)'),
    'self_part': (['var o = Outer(1)'], 'o.c.is_it(o.c)'),
    'self_part_other': (['var o = Outer(1)', 'var u = Outer(1)'], 'not o.c.is_it(u.c)'),
    'self_handle': (['val o = shared Outer(1)'], 'o.c.is_it(o.c)'),
    'self_read': (['var o = Cell(1)'], 'not o.reads_it(o)'),
    'self_left': (['var o = Outer(1)'], 'o.cell() == o.cell()'),
    'self_left_other': (['var o = Outer(1)', 'var u = Outer(1)'], 'o.cell() != u.cell()'),
    'self_left_named': (['var o = Outer(1)', 'val q: *Cell = o.c'], 'o.cell() == q'),
    'self_only': (['var o = Only(1)'], 'o.is_it(o)'),
    'self_only_read': (['var o = Only(1)'], 'o.reads_it(o)'),
    'nocopy': (['val o = Only(1)'], 'only_is(o, o)'),
    'nocopy_other': (['val o = Only(1)', 'val u = Only(1)'], 'not only_is(o, u)'),
    'nocopy_part': (['val o = Only(1)'], 'only_part(o, o.c)'),
    'value': (['val o = Cell(1)'], 'not cell_is(o, o)'),
    'value_var': (['var o = Cell(1)'], 'var_is(o, o)'),
    'value_var_other': (['var o = Cell(1)', 'var u = Cell(1)'], 'not var_is(o, u)'),
    'number': (['val o = Cell(1)', 'val p: *Int = o.n', 'val q: *Int = o.n'], 'p == q'),
    'number_self': (['var o = Cell(1)'], 'o.has_it(o.n)'),
    'captured_var': (['var o = Cell(1)', 'val q: *Cell = o', 'val g = func() -> Bool {\n            val p: *Cell = o\n            return p == q\n        }'], 'g()'),
    'captured_twice': (['val o = Cell(1)', 'val g = func() -> Bool {\n            val p: *Cell = o\n            val q: *Cell = o\n            return p == q\n        }'], 'g()'),
    'captured_only': (['val o = Only(1)', 'val q: *Only = o', 'val h = spawn("t") {\n            val p: *Only = o\n            return p == q\n        }', 'val g = await h'], 'g'),
    'captured_list': (['val o = [Cell(1)]', 'val q = through(o[0])', 'val h = spawn("t") { return q == through(o[0]) }', 'val g = await h'], 'g'),
    'captured_part': (['val o = Outer(1)', 'val q: *Cell = o.c', 'val g = func() -> Bool {\n            val p: *Cell = o.c\n            return p != q\n        }'], 'g()'),
    'returned': (['val o = Cell(1)', 'val u = Cell(1)'], 'second(u, o, true) == through(o)'),
    'stored': (['val o = Cell(1)', 'val w = Keep(o)', 'val v = Keep(o)'], 'w.p == v.p'),
    'stored_other': (['val o = Cell(1)', 'val u = Cell(1)', 'val w = Keep(o)', 'val v = Keep(u)'], 'w.p != v.p'),
}


# What `w.p`, `ps[0]` or `q` leads to is gone when it is read.
ENDED = {
    'block': ['val fs = [hit]', 'var w = Late()', 'if i >= 0 {\n            val o = Cell(0)\n            w.p = o\n        }', 'val u = Cell(0)', 'val q = w.p', 'if q != null { val z = fs[0](q.n) }'],
    'round': ['val fs = [hit]', 'var w = Late()', 'for k in range(2) {\n            val o = Cell(0)\n            val q = w.p\n            if q != null { val z = fs[0](q.n) }\n            w.p = o\n        }'],
    'call': ['val fs = [hit]', 'var w = Late()', 'val s = in_own(w)', 'val q = w.p', 'if q != null { val z = fs[0](q.n) }'],
}

HEAD += '''func in_own(var w: Late) -> Int {
    val o = Cell(0)
    w.p = o
    return 0
}
func only_part(x: Only, p: *Cell) -> Bool {
    val q: *Cell = x.c
    return p == q
}
func cell_is(x: Cell, p: *Cell) -> Bool {
    val q: *Cell = x
    return p == q
}
func var_is(var x: Cell, p: *Cell) -> Bool {
    val q: *Cell = x
    return p == q
}
func only_is(x: Only, p: *Only) -> Bool {
    val q: *Only = x
    return p == q
}
func if_two(p: *Cell, q: *Cell) -> Int {
    if p == q { return 0 }
    return hit(p.n)
}
func b_null(p: ?*Cell, n: Int) -> Int {
    if p != null { return 0 }
    return hit(n)
}
func b_shown(p: *Shown) -> Int { return hit(p.num()) }
'''


# Has a task a list that it captured where it lies?
GAPS = {'equal-captured_list-own'}


GROUP = 12   # loops in one program that is checked


def kind(name):
    return 2 if name.startswith('waits-') else int(is_over(name))


def is_gap(name):
    return name in GAPS


def is_over(name):
    """A function in a field that is not declared `threadsafe` is refused whatever it does (#2437)."""
    return name.split('-')[2:3] == ['field'] and not name.startswith(('during-', 'local-'))


def body(lines, parallel):
    say = '' if parallel else '        println("turn")\n'
    return '    for i in range(4)%s {\n%s%s    }\n' % (' parallel' if parallel else '', say, ''.join('        %s\n' % s for s in lines if s))


def head(hit):
    return HEAD.replace('    HIT\n', hit)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--only', default='')
    ap.add_argument('--part', default='0/1')
    ap.add_argument('--verdicts', action='store_true')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split('/'))
    todo = [c for n, c in enumerate(cells()) if n % parts == part and a.only in c[0]]
    with tempfile.TemporaryDirectory() as folder:
        src = head('    println("hit {n}")\n')
        src += ''.join('func cell_%d() {\n%s}\n' % (n, body(lines, False)) for n, (_, lines) in enumerate(todo))
        src += 'func main() {\n%s}\n' % ''.join('    println("cell")\n    cell_%d()\n' % n for n in range(len(todo)))
        path = os.path.join(folder, 'all.iron')
        with open(path, 'w') as f:
            f.write(src)
        p = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', path[:-5]], capture_output=True, text=True, timeout=600)
        if p.returncode:
            print('the loops without `parallel` do not build\n' + '\n'.join(s for s in re.split(r'\n\n', p.stdout + p.stderr) if 'error' in s)[:4000])
            return 1
        p = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=60)
        ran = p.stdout.split('cell\n')[1:]
        if p.returncode or len(ran) != len(todo):
            print('the loops without `parallel` stop: %d of %d\n%s\n%s' % (len(ran), len(todo), todo[len(ran) - 1], p.stderr[:2000]))
            return 1

        def check(mode, items):
            """What is said of each of the loops, which are in one program: a set of codes for each."""
            path = os.path.join(folder, 'c%d_%s.iron' % (items[0], mode))
            text, at = head(''), []
            for n in items:
                at.append(text.count('\n') + 1)
                text += 'func cell_%d() {\n%s}\n' % (n, body(todo[n][1], True))
            at.append(text.count('\n') + 1)
            with open(path, 'w') as f:
                f.write(text + 'func main() {\n%s    println("{pages[0].n}")\n}\n' % ''.join('    cell_%d()\n' % n for n in items))
            p = subprocess.run([ironc, 'check', '--no-cache', '--borrow-check=' + mode, path], capture_output=True, text=True, timeout=240)
            found = re.findall(r'error\[(E\d+)\][^\n]*\n\s*--> [^:]*:(\d+)', p.stdout + p.stderr)
            said = [{code for code, line in found if at[k] <= int(line) < at[k + 1]} for k in range(len(items))]
            if (p.returncode != 0) != bool(found) or p.returncode not in (0, 1) or any(not at[0] <= int(line) < at[-1] for _, line in found):
                said = [x | {'rc=%d' % p.returncode} for x in said]
            return said

        turns_of = [[set(re.findall(r'hit (\d+)', t)) for t in one.split('turn\n')[1:]] for one in ran]
        races_of = [any(x & y for x, y in itertools.combinations(turns, 2)) for turns in turns_of]
        # (a wait for an atomic is looked at in another way when other loops have one)
        kinds = [[n for n in range(len(todo)) if kind(todo[n][0]) == k] for k in range(3)]
        groups = []
        for mode in ('off', 'on'):
            for k, cells_of in enumerate(kinds):
                some = [n for n in cells_of if mode == 'off' or races_of[n]]
                size = 1 if k == 2 else GROUP
                groups += [(mode, some[i:i + size]) for i in range(0, len(some), size)]
        said_of = {'off': {}, 'on': {}}
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for (mode, items), said in zip(groups, pool.map(lambda g: check(*g), groups)):
                said_of[mode].update(zip(items, said))

        def verdict(n):
            name, lines = todo[n]
            race = races_of[n]
            said = [said_of[mode][n] for mode in (('off', 'on') if race else ('off',))]
            bad = []
            if len(turns_of[n]) != 4:
                bad.append('%d turns ran' % len(turns_of[n]))
            if race and not said[0]:
                bad.append('a race is accepted')
            if not race and is_over(name):
                bad += [] if said[0] else ['not refused for its field']
            elif not race and said[0]:
                bad.append('a correct loop is refused')
            if said[0] - {'E0379', 'E0380'}:
                bad.append('another error')
            if race and not said[1] & {'E0379', 'E0380'}:
                bad.append('a race is accepted with the checker')
            gap = False
            if race and is_gap(name):
                gap = bad == ['a race is accepted']
                bad = [] if gap else bad or ['listed as a gap, and right']
            return name, race, said, bad, gap, body(lines, True)

        rows = [verdict(n) for n in range(len(todo))]
    failed = 0
    for name, race, said, bad, gap, text in rows:
        if a.verdicts or bad:
            print('%-44s %-5s %s%s%s' % (name, 'race' if race else 'right', ' '.join(str(sorted(s)) for s in said), ' (gap)' if gap else '', '' if not bad else '  FAIL: ' + '; '.join(bad)))
        if bad and not a.verdicts:
            print(text)
        failed += bool(bad)
    with tempfile.TemporaryDirectory() as folder:
        for name, lines in ENDED.items() if part == 0 and not a.only else ():
            path = os.path.join(folder, name + '.iron')
            with open(path, 'w') as f:
                f.write(head('') + 'func main() {\n%s    println("{pages[0].n}")\n}\n' % body(lines, True))
            check = subprocess.run([ironc, 'check', '--no-cache', '--borrow-check=off', path], capture_output=True, text=True, timeout=120)
            if check.returncode:
                print('ended-%s: refused, or the check ended with %d\n%s' % (name, check.returncode, (check.stdout + check.stderr)[-800:]))
                failed += 1
                continue
            subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', path[:-5]], capture_output=True, timeout=300, check=True)
            ran = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=60)
            if not ran.returncode or not re.search('dangling|stale', ran.stderr):
                print('ended-%s: does not stop: %s' % (name, ran.stdout + ran.stderr))
                failed += 1
    races = sum(r[1] for r in rows)
    print('turn_pointer_matrix %s: %d races, %d correct loops, %d gaps, %d wrong' % (
        'FAILED' if failed or not rows else 'OK', races, len(rows) - races, sum(r[4] for r in rows), failed))
    return 1 if failed or not rows else 0


if __name__ == '__main__':
    sys.exit(main())
