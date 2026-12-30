#!/usr/bin/env python3
"""An object that a task's callee uses through a field (#3872, #3873).

A task calls something that uses an `Acc` held by what it is given, and beside
it the program makes a call that uses the `Acc` of a global. Neither side names
the object. Every program is a way for the value to hold it (HOLDS), a way for
it to be the global's or the function's own (ORIGINS), what the task does
(TASKS) and the call beside it (BESIDE). Where the two may be one object and
one side writes, the program must be E0379 (or E0380); every other one must be
accepted. MORE holds the programs outside the table.

Usage: held_object_matrix.py BUILD_DIR [-j N] [--part K/N] [--modes M,..] [--keep DIR] [CELL...]
       CELL is HOLD.ORIGIN.TASK.BESIDE, where any part may be `*`, or the name
       of one of MORE. --keep writes every program there, racing ones as
       bad_*.iron and the others as ok_*.iron.
"""
import argparse
import fnmatch
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
var cur = shared Acc(1)
func fire() { cur.v += 1 }
func peek() -> Int { return cur.v }
func add(a: shared Acc) { cur = a }
func work(a: shared Acc) -> Int {
    for i in range(20000) { a.v += 1 }
    return a.v
}
func look(a: shared Acc) -> Int {
    var s = 0
    for i in range(20000) { s += a.v }
    return s
}
'''
# name: (the declaration of Holder, whose `one()` hands out the object, and
# what else it needs; how to build one around `X`; the place of the object)
HOLDS = {
    'field': ('''object Holder {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func run() -> Int { return work(self.a) }
    readonly func see() -> Int { return look(self.a) }
    func set(a: shared Acc) { self.a = a }
    func publish() { cur = self.a }
}
''', 'Holder(X)', 'c.a'),
    'plain_write': ('''object Holder {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func run() -> Int {
        for i in range(20000) { self.a.v = i }
        return 1
    }
    readonly func see() -> Int {
        var s = 0
        for i in range(20000) { s += self.a.v }
        return s
    }
    func set(a: shared Acc) { self.a = a }
    func publish() {
        val x = self.a
        add(x)
    }
}
''', 'Holder(X)', 'c.a'),
    'list': ('''object Holder {
    var l: [shared Acc]
    init(a: shared Acc) { self.l = [a] }
    func run() -> Int { return work(self.l[0]) }
    readonly func see() -> Int { return look(self.l[0]) }
    func set(a: shared Acc) { self.l.push(a) }
    func publish() { for x in self.l { cur = x } }
}
''', 'Holder(X)', 'c.l[0]'),
    'deep': ('''object Inner {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func run() -> Int { return work(self.a) }
}
object Holder {
    val b: shared Inner
    init(a: shared Acc) { self.b = shared Inner(a) }
    func run() -> Int { return self.b.run() }
    readonly func see() -> Int { return look(self.b.a) }
    func set(a: shared Acc) { self.b.a = a }
    func publish() {
        val x = self.b.a
        add(x)
    }
}
''', 'Holder(X)', 'c.b.a'),
    'optional': ('''object Holder {
    var o: shared Acc?
    init(a: shared Acc) { self.o = a }
    func run() -> Int {
        val x = self.o
        if x != null { return work(x) }
        return 0
    }
    readonly func see() -> Int {
        val x = self.o
        if x != null { return look(x) }
        return 0
    }
    func set(a: shared Acc) { self.o = a }
    func publish() {
        val x = self.o
        if x != null { cur = x }
    }
}
''', 'Holder(X)', None),
}
MAKERS = '''func make() -> shared Holder { return shared Holder(shared Acc(1)) }
func make_named() -> shared Holder {
    val a = shared Acc(1)
    val h = shared Holder(a)
    return h
}
func make_cur() -> shared Holder { return shared Holder(cur) }
func make_left() -> shared Holder {
    val a = shared Acc(1)
    add(a)
    return shared Holder(a)
}
func same(h: shared Holder) -> shared Holder { return h }
func give(h: shared Holder) { h.publish() }
func give_deeper(h: shared Holder) { give(h) }
func put(h: shared Holder, a: shared Acc) { h.set(a) }
var gh: shared Holder? = null
func keep(h: shared Holder) { gh = h }
func from_kept() {
    val h = gh
    if h != null { h.publish() }
}
object Two {
    var h: shared Holder
    init(h: shared Holder) { self.h = h }
    func publish() { self.h.publish() }
}
'''
NEW = 'val c = shared HOLD(shared Acc(1))'
# name: (before the task, after the `await`, is it the global's object; 'E0380':
# a task puts it there, which is refused whatever else is done)
ORIGINS = {
    # the global's
    'built_around_cur': ('val c = shared HOLD(cur)', '', True),
    'named_and_added': ('val o = shared Acc(1)\nadd(o)\nval c = shared HOLD(o)', '', True),
    'added_after': ('val o = shared Acc(1)\nval c = shared HOLD(o)\nadd(o)', '', True),
    'assigned': ('val o = shared Acc(1)\nval c = shared HOLD(o)\ncur = o', '', True),
    'second_name': ('val o = shared Acc(1)\nval o2 = o\nval c = shared HOLD(o2)\nadd(o)', '', True),
    'leaked': (NEW + '\nc.publish()', '', True),
    'leaked_by_callee': (NEW + '\ngive_deeper(c)', '', True),
    'leaked_by_name': (NEW + '\nval d = c\nd.publish()', '', True),
    'leaked_by_same': (NEW + '\nsame(c).publish()', '', True),
    'leaked_from_list': (NEW + '\nval l = [c]\nl[0].publish()', '', True),
    'leaked_from_loop': (NEW + '\nval l = [c]\nfor h in l { h.publish() }', '', True),
    'leaked_from_pushed': (NEW + '\nvar l: [shared Holder] = []\nl.push(c)\nl[0].publish()', '', True),
    'leaked_from_map': (NEW + '\nvar m = Map[Int, shared Holder]()\nm.put(1, c)\nval g = m.get(1)\nif g != null { g.publish() }', '', True),
    'leaked_from_object': (NEW + '\nval t2 = shared Two(c)\nt2.publish()', '', True),
    'leaked_from_other': (NEW + '\nval t2 = shared Two(make())\nt2.h = c\nt2.publish()', '', True),
    'leaked_by_lambda': (NEW + '\nval k = func() { c.publish() }\nk()', '', True),
    'leaked_by_task': (NEW + '\nval q = spawn("q") {\n    c.publish()\n    return 1\n}\nval r = await q', '', 'E0380'),
    'kept_and_leaked': (NEW + '\nkeep(c)\nfrom_kept()', '', True),
    'set_to_cur': (NEW + '\nc.set(cur)', '', True),
    'put_cur': (NEW + '\nput(c, cur)', '', True),
    'put_cur_by_name': (NEW + '\nval d = c\nval g = cur\nput(d, g)', '', True),
    'put_cur_through_list': (NEW + '\nval l = [c]\nput(l[0], cur)', '', True),
    'made_of_cur': ('val c = make_cur()', '', True),
    'made_and_left': ('val c = make_left()', '', True),
    'var_other': ('var c = shared HOLD(shared Acc(1))\nif peek() < 5 { c = make_cur() }', '', True),
    'same_of_cur': ('val c = same(make_cur())', '', True),
    # the function's own
    'own': (NEW, '', False),
    'own_named': ('val o = shared Acc(1)\nval c = shared HOLD(o)', '', False),
    'own_other_added': ('val o = shared Acc(1)\nadd(shared Acc(2))\nval c = shared HOLD(o)', '', False),
    'own_made': ('val c = make()', '', False),
    'own_made_named': ('val c = make_named()', '', False),
    'own_same': ('val c = same(make())', '', False),
    'own_second_name': (NEW + '\nval d = c\nprintln("{d.see()}")', '', False),
    'own_in_list': (NEW + '\nval l = [c]\nprintln("{l.len()}")', '', False),
    'own_from_list': ('val l = [shared HOLD(shared Acc(1)), shared HOLD(shared Acc(2))]\nval c = l[0]', '', False),
    'own_in_object': (NEW + '\nval t2 = shared Two(c)\nprintln("{t2.h.see()}")', '', False),
    'own_set': (NEW + '\nc.set(shared Acc(3))', '', False),
    'own_put': (NEW + '\nval g = shared Acc(3)\nput(c, g)', '', False),
    'own_var': ('var c = shared HOLD(shared Acc(1))\nif peek() < 5 { c = make() }', '', False),
    'own_leaked_after': (NEW, 'c.publish()', False),
}
# name: (the task, does it write)
TASKS = {
    'method': ('return c.run()', True),
    'function': ('return hrun(c)', True),
    'second_name': ('val s = c\nreturn s.run()', True),
    'object': ('return work(PLACE)', True),
    'object_named': ('val s = PLACE\nreturn work(s)', True),
    'reads': ('return c.see()', False),
    'function_reads': ('return hsee(c)', False),
}
# name: (before the task, the call, does it write)
BESIDE = {
    'fire': ('', 'fire()', True),
    'peek': ('', 'z += peek()', False),
    'value': ('val f = get_f()', 'f()', True),
    'value_peek': ('val p = get_p()', 'z += p()', False),
}
# (A function value may be any that the program uses as one.)
VALUES = {'value': 'func get_f() -> func() -> Void { return fire }\n',
          'value_peek': 'func get_p() -> func() -> Int { return peek }\n'}
FEW = {('method', 'fire'), ('method', 'peek'), ('reads', 'fire'), ('reads', 'peek'), ('object_named', 'peek')}
ENDS = '''func hrun(h: shared Holder) -> Int { return h.run() }
func hsee(h: shared Holder) -> Int { return h.see() }
'''


def indent(text, by=1):
    return ''.join('    ' * by + line + '\n' for line in text.split('\n') if line)


def program_of(hold, origin, task, beside):
    decl, _, place = HOLDS[hold]
    before, after, _ = ORIGINS[origin]
    pre, call, _ = BESIDE[beside]
    body = before.replace('HOLD', 'Holder') + '\n' + pre + '\nvar z = 0\nval t = spawn("t") {\n'
    text = HEAD + decl + MAKERS + ENDS + VALUES.get(beside, '') + 'func main() {\n' + indent(body)
    text += indent(TASKS[task][0].replace('PLACE', place or ''), 2)
    return text + indent('}\nfor i in range(20000) { ' + call + ' }\nprintln("{await t} {z >= 0}")\n' + after) + '}\n'


# Programs outside the table. name: (after HEAD, does it race)
WORKER = '''object Stats {
    var n: Int
    init() { self.n = 0 }
    func hit() { self.n += 1 }
}
func count(s: shared Stats) -> Int {
    for i in range(20000) { s.hit() }
    return s.n
}
var latest = shared Stats()
func now() -> Int { return latest.n }
object Worker {
    val s: shared Stats
    init() { self.s = shared Stats() }
    func run() -> Int { return count(self.s) }
}
'''
LOOP = '''object Holder {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func run() -> Int { return work(self.a) }
}
func main() {
    BEFORE
    for i in range(3) {
        IN
        val t = spawn("t") { return c.run() }
        println("{peek()}")
        println("{await t}")
        AFTER
    }
}
'''


def loop(before, inside, after):
    return LOOP.replace('BEFORE', before or 'val none = 0').replace('IN\n', inside + '\n').replace('AFTER', after)


def main_of(text):
    return 'func main() {\n' + indent(text) + '}\n'


BLOCKS = '''object Holder {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func run() -> Int { return work(self.a) }
}
object Ends {
    val h: shared Holder
    drop { BLOCK }
}
func end(h: shared Holder) -> Int {
    val e = Ends(h)
    return 1
}
func main() {
    val c = shared Holder(shared Acc(1))
    println("{end(c)}")
    val t = spawn("t") { return c.run() }
    println("{peek()}")
    println("{await t}")
}
'''
IFACE = '''interface Uses {
    func take(h: shared Holder)
}
object Holder {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
    func run() -> Int { return work(self.a) }
}
object Quiet impl Uses {
    val k: Int
    func take(h: shared Holder) { println("{h.a.v}") }
}
object Loud impl Uses {
    val k: Int
    func take(h: shared Holder) { BODY }
}
func pick(n: Int) -> Uses {
    if n > 5 { return Loud(1) }
    return Quiet(1)
}
func main() {
    val c = shared Holder(shared Acc(1))
    var u = pick(peek())
    u.take(c)
    val t = spawn("t") { return c.run() }
    println("{peek()}")
    println("{await t}")
}
'''
MORE = {
    'item_1': (WORKER + main_of('val w = shared Worker()\nval t = spawn("t") { return count(w.s) }\n'
                                'println("{now()}")\nprintln("{await t}")'), False),
    'item_1_named': (WORKER + main_of('val w = shared Worker()\nval s = w.s\nval t = spawn("t") { return count(s) }\n'
                                      'println("{now()}")\nprintln("{await t}")'), False),
    'item_1_added': (WORKER + main_of('val w = shared Worker()\nlatest = w.s\nval t = spawn("t") { return count(w.s) }\n'
                                      'println("{now()}")\nprintln("{await t}")'), True),
    'item_1_added_by_name': (WORKER + main_of('val w = shared Worker()\nval s = w.s\nlatest = s\n'
                                              'val t = spawn("t") { return w.run() }\n'
                                              'println("{now()}")\nprintln("{await t}")'), True),
    'item_2_list': (main_of('val c = shared Acc(1)\nval h = [c]\nprintln("{h.len()}")\nval t = spawn("t") { return work(c) }\n'
                            'println("{peek()}")\nprintln("{await t}")'), False),
    'item_2_list_added': (main_of('val c = shared Acc(1)\nval h = [c]\nadd(h[0])\nval t = spawn("t") { return work(c) }\n'
                                  'println("{peek()}")\nprintln("{await t}")'), True),
    'item_5': ('func tune(a: shared Acc) -> shared Acc {\n    a.v = 3\n    return a\n}\n'
               + main_of('val s = tune(shared Acc(1))\nval t = spawn("t") { return work(s) }\n'
                         'println("{peek()}")\nprintln("{await t}")'), False),
    'item_5_kept': ('func tune(a: shared Acc) -> shared Acc {\n    cur = a\n    return a\n}\n'
                    + main_of('val s = tune(shared Acc(1))\nval t = spawn("t") { return work(s) }\n'
                              'println("{peek()}")\nprintln("{await t}")'), True),
    'item_7': (main_of('val s = shared Acc(1)\nval w = s.weak()\nval t = spawn("t") { return work(s) }\n'
                       'println("{peek()}")\nprintln("{await t}")'), False),
    'item_7_added': (main_of('val s = shared Acc(1)\nval w = s.weak()\nval b = w.shared()\nif b != null { add(b) }\n'
                             'val t = spawn("t") { return work(s) }\nprintln("{peek()}")\nprintln("{await t}")'), True),
    'two_workers': (WORKER + main_of('val a = shared Worker()\nval b = shared Worker()\nval t = spawn("t") { return a.run() }\n'
                                     'val u = spawn("u") { return b.run() }\nprintln("{now()}")\n'
                                     'println("{await t} {await u}")'), False),
    'turn_new': (loop('', 'val c = shared Holder(shared Acc(i))', ''), False),
    'turn_put_after': (loop('', 'val c = shared Holder(shared Acc(i))', 'val x = c.a\n        add(x)'), False),
    'turn_same_put_after': (loop('val c = shared Holder(shared Acc(1))', '', 'val x = c.a\n        add(x)'), True),
    'turn_part_put_after': (loop('val w = shared Holder(shared Acc(1))', 'val c = shared Holder(w.a)', 'val x = c.a\n        add(x)'), True),
    'turn_part_name_put_after': (loop('val w = shared Holder(shared Acc(1))',
                                      'val s = w.a\n        val c = shared Holder(s)', 'add(s)'), True),
    'drop_block_leaks': (BLOCKS.replace('BLOCK', 'cur = self.h.a'), True),
    'drop_block_reads': (BLOCKS.replace('BLOCK', 'println("{self.h.a.v}")'), False),
    'implementor_leaks': (IFACE.replace('BODY', 'add(h.a)'), True),
    'implementor_reads': (IFACE.replace('BODY', 'println("{h.a.v + 1}")'), False),
    'channel_leaks': (LOOP.split('func main')[0] + main_of(
        'val c = shared Holder(shared Acc(1))\nval ch = Channel[shared Holder](2)\nch.send(c)\nval g = ch.recv()\n'
        'if g != null { add(g.a) }\n'
        'val t = spawn("t") { return c.run() }\nprintln("{peek()}")\nprintln("{await t}")'), True),
    'task_gives_back': (LOOP.split('func main')[0] + main_of(
        'val c = shared Holder(shared Acc(1))\nval q = spawn("q") { return c }\nval g = await q\nadd(g.a)\n'
        'val t = spawn("t") { return c.run() }\nprintln("{peek()}")\nprintln("{await t}")'), True),
    'init_takes_cur': ('object Holder {\n    var a: shared Acc\n    init() { self.a = cur }\n'
                       '    func run() -> Int { return work(self.a) }\n}\n'
                       + main_of('val c = shared Holder()\nval t = spawn("t") { return c.run() }\n'
                                 'println("{peek()}")\nprintln("{await t}")'), True),
    'init_leaves': ('object Holder {\n    var a: shared Acc\n    init() {\n        self.a = shared Acc(1)\n        cur = self.a\n    }\n'
                    '    func run() -> Int { return work(self.a) }\n}\n'
                    + main_of('val c = shared Holder()\nval t = spawn("t") { return c.run() }\n'
                              'println("{peek()}")\nprintln("{await t}")'), True),
    'reduce_hands_back_cur': (LOOP.split('func main')[0] + 'func fold(q: shared Acc, h: shared Holder) -> shared Acc {\n    h.a = q\n    return cur\n}\n'
                              + main_of('val c = shared Holder(shared Acc(1))\nval l = [c, c]\nl.reduce(shared Acc(5), fold)\n'
                                        'val t = spawn("t") { return c.run() }\nprintln("{peek()}")\nprintln("{await t}")'), True),
    'reduce_lambda_hands_back_cur': (LOOP.split('func main')[0] + main_of(
        'val c = shared Holder(shared Acc(1))\nval l = [c, c]\nval n = l.reduce(shared Acc(5), func(q: shared Acc, h: shared Holder) -> shared Acc {\n'
        '    h.a = q\n    return cur\n}).v\nprintln("{n}")\n'
        'val t = spawn("t") { return c.run() }\nprintln("{peek()}")\nprintln("{await t}")'), True),
    'given_by_the_caller': (LOOP.split('func main')[0] + '''func start(c: shared Holder) {
    val t = spawn("t") { return c.run() }
    println("{peek()}")
    println("{await t}")
}
''' + main_of('start(shared Holder(cur))'), True),
}


# The ways for the holder `c` to get to code that has it under another name:
# (what is declared, what runs before the task). `PUT` is what that code does
# with the holder `h`: publish the object, or only read it.
ROUTES = {
    'init': ('object Reg {\n    val k: Int\n    init(h: shared Holder) {\n        self.k = 1\n        PUT\n    }\n}\n',
             'val r = Reg(c)\nprintln("{r.k}")'),
    'init_shared': ('object Reg {\n    val k: Int\n    init(h: shared Holder) {\n        self.k = 1\n        PUT\n    }\n}\n',
                    'val r = shared Reg(c)\nprintln("{r.k}")'),
    'init_named': ('object Reg {\n    val k: Int\n    init of(h: shared Holder) {\n        self.k = 1\n        PUT\n    }\n}\n',
                   'val r = Reg.of(c)\nprintln("{r.k}")'),
    'init_patched': ('object Tag {\n    var v: Int\n    init() { self.v = 1 }\n}\npatch object Tag {\n    init reg(h: shared Holder) {\n        self.v = 3\n        PUT\n    }\n}\n',
                     'val r = Tag.reg(c)\nprintln("{r.v}")'),
    'init_keeps': ('object Reg {\n    val h: shared Holder\n    init(h: shared Holder) { self.h = h }\n'
                   '    func go() {\n        val h = self.h\n        PUT\n    }\n}\n',
                   'var r = Reg(c)\nr.go()'),
    'init_in_list': ('object Reg {\n    val k: Int\n    init(h: shared Holder) {\n        self.k = 1\n        PUT\n    }\n}\n',
                     'val r = [Reg(c)]\nprintln("{r.len()}")'),
    'recursion': ('func down(h: shared Holder, n: Int) {\n    if n > 0 { down(h, n - 1) }\n    PUT\n}\n', 'down(c, 3)'),
    'recursion_of_two': ('func ping(h: shared Holder, n: Int) {\n    if n > 0 { pong(h, n - 1) }\n}\n'
                         'func pong(h: shared Holder, n: Int) {\n    PUT\n    ping(h, n)\n}\n', 'ping(c, 3)'),
    'map': ('', 'var m = Map[Int, shared Holder]()\nm.put(1, c)\nval h = m.get(1)\nif h != null { PUT }'),
    'map_loop': ('', 'var m = Map[Int, shared Holder]()\nm.put(1, c)\nfor h in m.values() { PUT }'),
    'map_or': ('', 'val m = Map[Int, shared Holder]()\nval h = m.get_or(1, c)\nPUT'),
    'channel': ('', 'val m = Channel[shared Holder](2)\nm.send(c)\nval h: shared Holder = m.recv()\nPUT'),
    'channel_shared': ('', 'val m = shared Channel[shared Holder](2)\nm.send(c)\nval h: shared Holder = m.recv()\nPUT'),
    'lock': ('', 'val m = Mutex[shared Holder](c)\nval g = m.lock()\nval h = g.get()\nPUT'),
    'lock_set': ('', 'val m = Mutex[shared Holder](shared Holder(shared Acc(2)))\nm.lock().set(c)\nval g = m.lock()\nval h = g.get()\nPUT'),
    'generic': ('object Bx[T] {\n    var x: T\n    init(x: T) { self.x = x }\n}\n', 'val b = Bx[shared Holder](c)\nval h = b.x\nPUT'),
    'tuple': ('', 'val (h, n) = (c, 1)\nprintln("{n}")\nPUT'),
    'enum': ('enum Has {\n    One(shared Holder),\n    Two\n}\n', 'val e = Has.One(c)\nmatch e {\n    Has.One(h) -> { PUT }\n    else -> { }\n}'),
    'match_value': ('', 'val h = match c.a.v {\n    1 -> c\n    else -> c\n}\nPUT'),
    'lambda_called': ('', 'val f = func() { val h = c\n    PUT }\nf()'),
    'lambda_kept': ('object Cb {\n    val f: func() -> Void\n    init(f: func() -> Void) { self.f = f }\n}\n',
                    'val k = Cb(func() { val h = c\n    PUT })\nk.f()'),
    'list_lambda': ('', 'val l = [c]\nl.forEach(func(h: shared Holder) { PUT })'),
    'list_lambda_map': ('', 'val l = [c]\nval n = l.map(func(h: shared Holder) -> Int {\n    PUT\n    return 1\n})\nprintln("{n.len()}")'),
    'list_function': ('func each(h: shared Holder) { PUT }\n', 'val l = [c]\nl.forEach(each)'),
    'list_reduce_number': ('', 'val l = [c]\nval n = l.reduce(0, func(s: Int, h: shared Holder) -> Int {\n    PUT\n    return s + 1\n})\nprintln("{n}")'),
    'list_filter': ('', 'val l = [c]\nval k = l.filter(func(h: shared Holder) -> Bool { return true })\nfor h in k { PUT }'),
}
# Correct programs whose task or function works through one more of these.
WORKS = {
    'work_map': 'object Wk {\n    var m: Map[Int, shared Acc]\n    init() { self.m = Map[Int, shared Acc]() }\n    func run() -> Int {\n'
                '        self.m.put(1, shared Acc(1))\n        val s = self.m.get(1)\n        if s != null { s.v += 1 }\n        return 1\n    }\n}\n',
    'work_function': 'object Wk {\n    val a: shared Acc\n    val f: threadsafe func(Int) -> Int\n    init() {\n        self.a = shared Acc(1)\n'
                     '        self.f = func(x: Int) -> Int { return x + 1 }\n    }\n    func run() -> Int {\n        self.a.v = self.f(1)\n'
                     '        return 1\n    }\n}\n',
    'work_list': 'func up(a: shared Acc) { a.v += 1 }\nobject Wk {\n    var l: [shared Acc]\n    init() { self.l = [shared Acc(1)] }\n'
                 '    func run() -> Int {\n        self.l.forEach(up)\n        for a in self.l { work(a) }\n        return 1\n    }\n}\n',
}


def cells():
    out = {}
    for r, (decls, before) in ROUTES.items():
        for what, put in (('leaks', 'add(h.a)'), ('reads', 'println("{h.a.v}")')):
            text = LOOP.split('func main')[0] + decls + main_of(
                'val c = shared Holder(shared Acc(1))\n' + before + '\nval t = spawn("t") { return c.run() }\n'
                'println("{peek()}")\nprintln("{await t}")')
            out[f'{r}_{what}'] = (HEAD + text.replace('PUT', put), what == 'leaks')
    for w, decls in WORKS.items():
        out[w] = (HEAD + decls + main_of('val c = shared Wk()\nval t = spawn("t") { return c.run() }\n'
                                         'println("{peek()}")\nprintln("{await t}")'), False)
    for h in HOLDS:
        for o in ORIGINS:
            for t in TASKS:
                if t.startswith('object') and HOLDS[h][2] is None:
                    continue
                for b in BESIDE:
                    # (The way to the object is one question, the use of it
                    # another: all of the uses are crossed for one holder.)
                    if h != 'field' and (t, b) not in FEW:
                        continue
                    races = ORIGINS[o][2] == 'E0380' or (ORIGINS[o][2] and (TASKS[t][1] or BESIDE[b][2]))
                    if o == 'leaked_by_lambda' and b in VALUES:
                        continue  # (that lambda is one more function used as a value)
                    out[f'{h}.{o}.{t}.{b}'] = (program_of(h, o, t, b), races)
    for name, (text, races) in MORE.items():
        out[name] = (HEAD + text, races)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--part', default='1/1')
    ap.add_argument('--modes', default='on,strict,off')
    ap.add_argument('--keep')
    ap.add_argument('cells', nargs='*')
    args = ap.parse_intermixed_args()
    ironc = os.path.join(os.path.abspath(args.build), 'ironc')
    todo = {n: c for n, c in cells().items() if not args.cells or any(fnmatch.fnmatch(n, p) for p in args.cells)}
    part, parts = (int(x) for x in args.part.split('/'))
    todo = dict(list(todo.items())[part - 1::parts])
    checks = [0]
    with tempfile.TemporaryDirectory() as tmp:
        where = args.keep or tmp
        os.makedirs(where, exist_ok=True)

        def check(item):
            name, (text, races) = item
            path = os.path.join(where, ('bad_' if races else 'ok_') + name.replace('.', '-') + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            wrong = []
            for mode in args.modes.split(','):
                # (With the checker off the rule does not run: one of a table
                # row shows that nothing else refuses the program.)
                if mode == 'off' and name.count('.') and not name.endswith('.method.fire'):
                    continue
                checks[0] += 1
                r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True,
                                   timeout=120)
                said = r.stdout + r.stderr
                refused = 'error[E0379]' in said or 'error[E0380]' in said
                good = refused if races and mode != 'off' else r.returncode == 0
                if not good:
                    wrong.append(f'{name} ({mode}): expected {"E0379" if races and mode != "off" else "accepted"}, '
                                 f'exit {r.returncode}\n{said[:600]}')
            return wrong

        with ThreadPoolExecutor(args.j) as pool:
            bad = [w for ws in pool.map(check, todo.items()) for w in ws]
    for w in bad[:2000]:
        print(w)
    print(f'{len(todo)} programs, {checks[0]} checks, {len(bad)} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
