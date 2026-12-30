#!/usr/bin/env python3
"""An object that a function takes out of a channel it is given (#3898).

A task calls a function that takes an `Acc` out of a channel and uses it, and
beside the task the program makes a call that uses the `Acc` of a global.
Neither side names the object, and the task has it from whoever sent it. Every
program is a way for the function to take it (TAKES), what it does with it
(USES), where the object on the channel comes from (ORIGINS) and the call
beside the task (BESIDE). Where the two may be one object and one side writes,
the program must be E0379; every other one must be accepted. MORE holds the
programs outside the table.

Usage: received_object_matrix.py BUILD_DIR [-j N] [--part K/N] [--modes M,..] [--keep DIR] [--tsan] [CELL...]
       CELL is TAKE.USE.ORIGIN.BESIDE, where any part may be `*`, or the name
       of one of MORE. --keep writes every program there, racing ones as
       bad_*.iron and the others as ok_*.iron. --tsan builds each with the
       checker off and runs it under ThreadSanitizer instead, which must
       report the racing ones and nothing else.
"""
import argparse
import fnmatch
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

N = 20000
HEAD = f'''object Acc {{
    var v: Int
    init(v: Int) {{ self.v = v }}
    func up() {{ self.v += 1 }}
}}
object Msg {{
    var a: shared Acc
    init(a: shared Acc) {{ self.a = a }}
}}
var cur = shared Acc(1)
func fire() {{ cur.v += 1 }}
func peek() -> Int {{ return cur.v }}
func add(a: shared Acc) {{ cur = a }}
func work(a: shared Acc) -> Int {{
    for i in range({N}) {{ a.v += 1 }}
    return a.v
}}
func look(a: shared Acc) -> Int {{
    var s = 0
    for i in range({N}) {{ s += a.v }}
    return s
}}
func own(a: shared Acc) {{ if a.v < 0 {{ println("no") }} }}
func put(ch: shared Channel[shared Acc], a: shared Acc) {{ ch.send(a) }}
func take_one(ch: shared Channel[shared Acc]) -> shared Acc {{ return ch.recv() }}
'''
# name: (what is declared, the call in the task). USE is what is done with the
# object `a` and gives an Int; `c` is the channel.
CH = 'ch: shared Channel[shared Acc]'
TAKES = {
    'recv': (f'func go({CH}) -> Int {{\n    val a: shared Acc = ch.recv()\n    USE\n}}\n', 'go(c)'),
    'next': (f'func go({CH}) -> Int {{\n    val a = ch.next()\n    if a != null {{ USE }}\n    return 0\n}}\n', 'go(c)'),
    'recv_or_stop': (f'func go({CH}) -> Int {{\n    val a = ch.recv_or_stop()\n    if a != null {{ USE }}\n    return 0\n}}\n', 'go(c)'),
    'deeper': (f'func in_go({CH}) -> Int {{\n    val a: shared Acc = ch.recv()\n    USE\n}}\nfunc go({CH}) -> Int {{ return in_go(ch) }}\n', 'go(c)'),
    'handed_out': (f'func go({CH}) -> Int {{\n    val a = take_one(ch)\n    USE\n}}\n', 'go(c)'),
    'handed_out_twice': (f'func take_two({CH}) -> shared Acc {{ return take_one(ch) }}\nfunc go({CH}) -> Int {{\n    val a = take_two(ch)\n    USE\n}}\n', 'go(c)'),
    'handed_in_a_message': (f'func take_msg({CH}) -> Msg {{ return Msg(ch.recv()) }}\nfunc go({CH}) -> Int {{\n    val m = take_msg(ch)\n    val a = m.a\n    USE\n}}\n', 'go(c)'),
    'left_in_a_parameter': (f'func load(m: shared Msg, {CH}) {{ m.a = ch.recv() }}\nfunc go({CH}) -> Int {{\n    val m = shared Msg(shared Acc(0))\n    load(m, ch)\n    val a = m.a\n    USE\n}}\n', 'go(c)'),
    'left_by_init': (f'object Got {{\n    var a: shared Acc\n    init({CH}) {{ self.a = ch.recv() }}\n}}\nfunc go({CH}) -> Int {{\n    val m = Got(ch)\n    val a = m.a\n    USE\n}}\n', 'go(c)'),
    'left_in_self': (f'object Srv {{\n    val ch: shared Channel[shared Acc]\n    var a: shared Acc\n    init({CH}) {{\n        self.ch = ch\n        self.a = shared Acc(0)\n    }}\n    func fetch() {{ self.a = self.ch.recv() }}\n    func go() -> Int {{\n        self.fetch()\n        val a = self.a\n        USE\n    }}\n}}\n', 's.go()'),
    'field': (f'object Srv {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n    func go() -> Int {{\n        val a: shared Acc = self.ch.recv()\n        USE\n    }}\n}}\n', 's.go()'),
    'field_unnamed': (f'object Srv {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n    func go() -> Int {{\n        val a: shared Acc = self.ch.recv()\n        USE\n    }}\n}}\n', 'Srv(c).go()'),
    'list_of_channels': ('func go(l: [shared Channel[shared Acc]]) -> Int {\n    val a: shared Acc = l[0].recv()\n    USE\n}\n', 'go([c])'),
    'loop_over_channels': ('func go(l: [shared Channel[shared Acc]]) -> Int {\n    for ch in l {\n        val a: shared Acc = ch.recv()\n        USE\n    }\n    return 0\n}\n', 'go([c])'),
    'renamed_channel': (f'func go({CH}) -> Int {{\n    val q = ch\n    val a: shared Acc = q.recv()\n    USE\n}}\n', 'go(c)'),
    'assigned': (f'func go({CH}) -> Int {{\n    var a = shared Acc(0)\n    a = ch.recv()\n    USE\n}}\n', 'go(c)'),
    'in_a_list': (f'func go({CH}) -> Int {{\n    var l: [shared Acc] = []\n    l.push(ch.recv())\n    val a = l[0]\n    USE\n}}\n', 'go(c)'),
    'in_a_map': (f'func go({CH}) -> Int {{\n    var m = Map[Int, shared Acc]()\n    m.put(1, ch.recv())\n    val a = m.get(1)\n    if a != null {{ USE }}\n    return 0\n}}\n', 'go(c)'),
    'list_loop': (f'func go({CH}) -> Int {{\n    val l = [ch.recv()]\n    for a in l {{ USE }}\n    return 0\n}}\n', 'go(c)'),
    'tuple': (f'func go({CH}) -> Int {{\n    val (a, n) = (ch.recv(), 1)\n    if n > 5 {{ return 0 }}\n    USE\n}}\n', 'go(c)'),
    'enum': (f'enum Has {{\n    One(shared Acc),\n    Two\n}}\nfunc go({CH}) -> Int {{\n    val e = Has.One(ch.recv())\n    match e {{\n        Has.One(a) -> {{ USE }}\n        else -> {{ }}\n    }}\n    return 0\n}}\n', 'go(c)'),
    'worker_loop': (f'func go({CH}) -> Int {{\n    var n = 0\n    while n < 1 {{\n        val a: shared Acc = ch.recv()\n        n += 1\n        USE\n    }}\n    return n\n}}\n', 'go(c)'),
    'own_channel': (f'func go({CH}) -> Int {{\n    val q = Channel[shared Acc](1)\n    q.send(ch.recv())\n    val a: shared Acc = q.recv()\n    USE\n}}\n', 'go(c)'),
    'given_function': (f'func each({CH}, f: func(shared Acc) -> Int) -> Int {{ return f(ch.recv()) }}\nfunc one(a: shared Acc) -> Int {{ USE }}\nfunc go({CH}) -> Int {{ return each(ch, one) }}\n', 'go(c)'),
    'given_lambda': (f'func each({CH}, f: func(shared Acc) -> Int) -> Int {{ return f(ch.recv()) }}\nfunc go({CH}) -> Int {{\n    return each(ch, func(a: shared Acc) -> Int {{ USE }})\n}}\n', 'go(c)'),
    'function_of_the_channel': (f'func run_it(f: func(shared Channel[shared Acc]) -> Int, {CH}) -> Int {{ return f(ch) }}\nfunc one({CH}) -> Int {{\n    val a: shared Acc = ch.recv()\n    USE\n}}\nfunc go({CH}) -> Int {{ return run_it(one, ch) }}\n', 'go(c)'),
    'interface': (f'interface Takes {{\n    func go({CH}) -> Int\n}}\nobject Tk impl Takes {{\n    val k: Int\n    func go({CH}) -> Int {{\n        val a: shared Acc = ch.recv()\n        USE\n    }}\n}}\nfunc pick() -> Takes {{ return Tk(1) }}\nfunc go({CH}) -> Int {{\n    var t = pick()\n    return t.go(ch)\n}}\n', 'go(c)'),
    'generic': (f'func first[T](ch: shared Channel[T]) -> T {{ return ch.recv() }}\nfunc go({CH}) -> Int {{\n    val a = first[shared Acc](ch)\n    USE\n}}\n', 'go(c)'),
    'getter': (f'func same({CH}) -> shared Channel[shared Acc] {{ return ch }}\nfunc go({CH}) -> Int {{\n    val a: shared Acc = same(ch).recv()\n    USE\n}}\n', 'go(c)'),
    'getter_of_self': (f'object Srv {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n    func src() -> shared Channel[shared Acc] {{ return self.ch }}\n    func go() -> Int {{\n        val a: shared Acc = self.src().recv()\n        USE\n    }}\n}}\n', 's.go()'),
    'service_of_the_callee': (f'object In {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n    func go() -> Int {{\n        val a: shared Acc = self.ch.recv()\n        USE\n    }}\n}}\nfunc go({CH}) -> Int {{\n    var s = In(ch)\n    return s.go()\n}}\n', 'go(c)'),
    'service_made': (f'object In {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n}}\nfunc made({CH}) -> In {{ return In(ch) }}\nfunc go({CH}) -> Int {{\n    val s = made(ch)\n    val a: shared Acc = s.ch.recv()\n    USE\n}}\n', 'go(c)'),
    'channel_left_in_a_parameter': (f'object In {{\n    var ch: shared Channel[shared Acc]\n    init() {{ self.ch = shared Channel[shared Acc](1) }}\n}}\nfunc link(s: shared In, {CH}) {{ s.ch = ch }}\nfunc go({CH}) -> Int {{\n    val s = shared In()\n    link(s, ch)\n    val a: shared Acc = s.ch.recv()\n    USE\n}}\n', 'go(c)'),
    'default_method': (f'interface Src {{\n    func ch() -> shared Channel[shared Acc]\n    func go() -> Int {{\n        val a: shared Acc = self.ch().recv()\n        USE\n    }}\n}}\nobject Srv impl Src {{\n    val q: shared Channel[shared Acc]\n    init({CH}) {{ self.q = ch }}\n    func ch() -> shared Channel[shared Acc] {{ return self.q }}\n}}\n', 's.go()'),
    'drop_block': (f'func one(a: shared Acc) -> Int {{ USE }}\nobject End {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n    drop {{ println("{{one(self.ch.recv())}}") }}\n}}\nfunc go({CH}) -> Int {{\n    val e = End(ch)\n    return 1\n}}\n', 'go(c)'),
    'function_returns_it': (f'func app(f: func() -> shared Acc) -> shared Acc {{ return f() }}\nfunc go({CH}) -> Int {{\n    val a = app(func() -> shared Acc {{ return ch.recv() }})\n    USE\n}}\n', 'go(c)'),
    'function_returns_it_there': (f'func app(f: func() -> shared Acc) -> Int {{\n    val a = f()\n    USE\n}}\nfunc go({CH}) -> Int {{ return app(func() -> shared Acc {{ return ch.recv() }}) }}\n', 'go(c)'),
    'mapped': (f'func go({CH}) -> Int {{\n    val l = [ch]\n    val r = l.map(take_one)\n    val a = r[0]\n    USE\n}}\n', 'go(c)'),
    'own_lock_by_guard': (f'func go({CH}) -> Int {{\n    val m = Mutex(shared Acc(0))\n    val g = m.lock()\n    g.set(ch.recv())\n    val a = g.get()\n    USE\n}}\n', 'go(c)'),
    'channel_in_a_lock': (f'func go(m: shared Mutex[shared Channel[shared Acc]]) -> Int {{\n    val q = m.lock().get()\n    val a: shared Acc = q.recv()\n    USE\n}}\n', 'go(shared Mutex(c))'),
    'var_parameter': (f'func load(var a: shared Acc, {CH}) {{ a = ch.recv() }}\nfunc go({CH}) -> Int {{\n    var a = shared Acc(0)\n    load(a, ch)\n    USE\n}}\n', 'go(c)'),
    'interface_result': ('interface Src {\n    readonly func ex(ch: shared Channel[shared Acc]) -> shared Acc\n}\nobject S1 impl Src {\n    val k: Int\n    init() { self.k = 1 }\n    readonly func ex(ch: shared Channel[shared Acc]) -> shared Acc { return ch.recv() }\n}\nfunc of(j: Src, ch: shared Channel[shared Acc]) -> shared Acc { return j.ex(ch) }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    val a: shared Acc = of(S1(), ch)\n    USE\n}\n', 'go(c)'),
    'interface_left_in_a_parameter': ('interface Src {\n    readonly func ex(ch: shared Channel[shared Acc], m: shared Msg)\n}\nobject S1 impl Src {\n    val k: Int\n    init() { self.k = 1 }\n    readonly func ex(ch: shared Channel[shared Acc], m: shared Msg) { m.a = ch.recv() }\n}\nfunc of(j: Src, ch: shared Channel[shared Acc], m: shared Msg) { j.ex(ch, m) }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    val m = shared Msg(shared Acc(0))\n    of(S1(), ch, m)\n    val a = m.a\n    USE\n}\n', 'go(c)'),
    'moved_to_a_channel': ('func mv(ch: shared Channel[shared Acc], m: shared Channel[shared Acc]) { m.send(ch.recv()) }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    val m = shared Channel[shared Acc](1)\n    mv(ch, m)\n    val a: shared Acc = m.recv()\n    USE\n}\n', 'go(c)'),
    'sent_on_by_a_callee': ('func deep(m: shared Channel[shared Acc], a: shared Acc) { put(m, a) }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    val m = shared Channel[shared Acc](1)\n    deep(m, ch.recv())\n    val a: shared Acc = m.recv()\n    USE\n}\n', 'go(c)'),
    'channel_in_a_channel': ('func mv(ch: shared Channel[shared Acc], m: shared Channel[shared Channel[shared Acc]]) { m.send(ch) }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    val m = shared Channel[shared Channel[shared Acc]](1)\n    mv(ch, m)\n    val q: shared Channel[shared Acc] = m.recv()\n    val a: shared Acc = q.recv()\n    USE\n}\n', 'go(c)'),
    'channel_put_in_a_lock': ('func mv(ch: shared Channel[shared Acc], m: shared Mutex[shared Channel[shared Acc]]) { m.lock().set(ch) }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    val m = shared Mutex(shared Channel[shared Acc](1))\n    mv(ch, m)\n    val g = m.lock()\n    val q = g.get()\n    val a: shared Acc = q.recv()\n    USE\n}\n', 'go(c)'),
    'error': ('enum Bad { Bad(shared Acc) }\nfunc got(ch: shared Channel[shared Acc]) -> Result[Int, Bad] { return Result.Err(Bad.Bad(ch.recv())) }\nfunc again(ch: shared Channel[shared Acc]) -> Result[Int, Bad] {\n    val n = try got(ch)\n    return Result.Ok(n)\n}\nfunc one(a: shared Acc) -> Int { USE }\nfunc go(ch: shared Channel[shared Acc]) -> Int {\n    return match again(ch) {\n        Result.Ok(n) -> n\n        Result.Err(e) -> match e { Bad.Bad(x) -> one(x) }\n    }\n}\n', 'go(c)'),
    'tried': (f'enum No {{ No }}\nfunc got({CH}) -> Result[shared Acc, No] {{ return Result.Ok(ch.recv()) }}\nfunc do_it({CH}) -> Result[Int, No] {{\n    val a = try got(ch)\n    return Result.Ok(one(a))\n}}\nfunc one(a: shared Acc) -> Int {{ USE }}\nfunc go({CH}) -> Int {{\n    return match do_it(ch) {{\n        Result.Ok(v) -> v\n        Result.Err(e) -> 0\n    }}\n}}\n', 'go(c)'),
}
# name: (what uses `a`, does it write)
USES = {
    'writes': ('return work(a)', True),
    'reads': ('return look(a)', False),
    'method': (f'for i in range({N}) {{ a.up() }}\nreturn 1', True),
    'place': (f'for i in range({N}) {{ a.v = i }}\nreturn 1', True),
    'read_place': (f'var s = 0\nfor i in range({N}) {{ s += a.v }}\nreturn s', False),
}
# name: (before the task, after it was started, is it the global's)
ORIGINS = {
    'added': ('val o = shared Acc(1)\nadd(o)\nc.send(o)', '', True),
    'added_after': ('val o = shared Acc(1)\nc.send(o)\nadd(o)', '', True),
    'the_global': ('c.send(cur)', '', True),
    'sent_by_callee': ('val o = shared Acc(1)\nadd(o)\nput(c, o)', '', True),
    'taken_and_added': ('put(c, shared Acc(1))\nval q: shared Acc = c.recv()\nadd(q)\nc.send(q)', '', True),
    'new': ('c.send(shared Acc(1))', '', False),
    'named': ('val o = shared Acc(1)\nown(o)\nc.send(o)', '', False),
    'new_by_callee': ('put(c, shared Acc(1))', '', False),
    'sent_later': ('', 'c.send(shared Acc(1))', False),
}
BESIDE = {'peek': ('z += peek()', False), 'fire': ('fire()', True)}


def indent(text, by=1):
    return ''.join('    ' * by + line + '\n' for line in text.split('\n') if line)


def program_of(take, use, origin, beside):
    decls, call = TAKES[take]
    before, later, _ = ORIGINS[origin]
    text = HEAD + decls.replace('USE', USES[use][0]) + 'func main() {\n    val c = shared Channel[shared Acc](4)\n'
    text += indent(before)
    if 's.go' in call:
        text += '    val s = shared Srv(c)\n'
    text += f'    var z = 0\n    val t = spawn("t") {{ return {call} }}\n' + indent(later)
    return text + f'    for i in range({N}) {{ {BESIDE[beside][0]} }}\n    println("{{await t}} {{z >= 0}}")\n}}\n'


def main_of(text):
    return 'func main() {\n' + indent(text) + '}\n'


GO = TAKES['recv'][0].replace('USE', 'return work(a)')
BUSY = f'for i in range({N}) {{ z += peek() }}\n'
# Programs outside the table. name: (after HEAD, does it race)
MORE = {
    'global_channel': ('val CH = shared Channel[shared Acc](4)\nfunc go() -> Int { return work(CH.recv()) }\n' + main_of(
        'val o = shared Acc(1)\nadd(o)\nCH.send(o)\nvar z = 0\nval t = spawn("t") { return go() }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'global_channel_handed': ('val CH = shared Channel[shared Acc](4)\nfunc of_ch() -> shared Acc { return CH.recv() }\nfunc go() -> Int { return work(of_ch()) }\n' + main_of(
        'val o = shared Acc(1)\nadd(o)\nCH.send(o)\nvar z = 0\nval t = spawn("t") { return go() }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'global_service': ('object Srv {\n    val ch: shared Channel[shared Acc]\n    init() { self.ch = shared Channel[shared Acc](4) }\n    func go() -> Int { return work(self.ch.recv()) }\n}\n'
                       'val SRV = shared Srv()\nfunc go() -> Int { return SRV.go() }\n' + main_of(
        'val o = shared Acc(1)\nadd(o)\nSRV.ch.send(o)\nvar z = 0\nval t = spawn("t") { return go() }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'message': ('func go(ch: shared Channel[shared Msg]) -> Int {\n    val m: shared Msg = ch.recv()\n    return work(m.a)\n}\n' + main_of(
        'val c = shared Channel[shared Msg](2)\nval m = shared Msg(shared Acc(1))\nadd(m.a)\nc.send(m)\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'message_own': ('func go(ch: shared Channel[shared Msg]) -> Int {\n    val m: shared Msg = ch.recv()\n    return work(m.a)\n}\n' + main_of(
        'val c = shared Channel[shared Msg](2)\nval m = shared Msg(shared Acc(1))\nc.send(m)\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), False),
    'plain_message': ('func go(ch: shared Channel[Msg]) -> Int {\n    val m = ch.recv()\n    return work(m.a)\n}\n' + main_of(
        'val c = shared Channel[Msg](2)\nc.send(Msg(cur))\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'message_untouched': ('func go(ch: shared Channel[shared Msg]) -> Int {\n    val m: shared Msg = ch.recv()\n    m.a = shared Acc(3)\n    return 1\n}\n' + main_of(
        'val c = shared Channel[shared Msg](2)\nval m = shared Msg(cur)\nc.send(m)\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), False),
    'passed_on': ('func go(ch: shared Channel[shared Acc], out: shared Channel[shared Acc]) -> Int {\n    out.send(ch.recv())\n    return 1\n}\n' + main_of(
        'val c = shared Channel[shared Acc](2)\nval d = shared Channel[shared Acc](2)\nc.send(cur)\nvar z = 0\nval t = spawn("t") { return go(c, d) }\n' + BUSY + 'println("{await t} {z >= 0}")'), False),
    'numbers': ('func go(ch: shared Channel[Int], a: shared Acc) -> Int {\n    a.v = ch.recv()\n    return 1\n}\n' + main_of(
        'val c = shared Channel[Int](2)\nval mine = shared Acc(1)\nc.send(4)\nvar z = 0\nval t = spawn("t") { return go(c, mine) }\n' + BUSY + 'println("{await t} {z >= 0}")'), False),
    'another_object': ('object Job {\n    var n: Int\n    init(n: Int) { self.n = n }\n}\nfunc go(ch: shared Channel[shared Job]) -> Int {\n    val j: shared Job = ch.recv()\n    j.n += 1\n    return j.n\n}\n' + main_of(
        'val c = shared Channel[shared Job](2)\nc.send(shared Job(1))\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), False),
    'global_nobody_copies': (GO + 'val ALONE = shared Acc(5)\nfunc alone() -> Int { return ALONE.v }\nfunc back(ch: shared Channel[shared Acc]) {\n    var z = 0\n    val t = spawn("t") { return go(ch) }\n'
                             f'    for i in range({N}) {{ z += alone() }}\n    println("{{await t}} {{z >= 0}}")\n}}\n' + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(shared Acc(1))\nback(c)'), False),
    'given_by_the_caller': (GO + 'func back(ch: shared Channel[shared Acc]) {\n    var z = 0\n    val t = spawn("t") { return go(ch) }\n' + indent(BUSY) + '    println("{await t} {z >= 0}")\n}\n' + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(cur)\nback(c)'), True),
    'named_beside': (GO + f'func back(ch: shared Channel[shared Acc]) {{\n    var z = 0\n    val t = spawn("t") {{ return go(ch) }}\n    for i in range({N}) {{ z += cur.v }}\n    println("{{await t}} {{z >= 0}}")\n}}\n' + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(cur)\nback(c)'), True),
    'named_by_a_local_beside': (GO + f'func back(ch: shared Channel[shared Acc]) {{\n    var z = 0\n    val h = cur\n    val t = spawn("t") {{ return go(ch) }}\n    for i in range({N}) {{ z += h.v }}\n    println("{{await t}} {{z >= 0}}")\n}}\n' + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(cur)\nback(c)'), True),
    'after_the_task': (GO + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(cur)\nval t = spawn("t") { return go(c) }\nprintln("{await t} {peek()}")'), False),
    'the_code_beside_receives': (GO + 'object Hg {\n    val c: shared Acc\n    init() { self.c = shared Acc(0) }\n}\nval H = shared Hg()\n'
                                 f'func hpeek() -> Int {{\n    var s = 0\n    for i in range({N}) {{ s += H.c.v }}\n    return s\n}}\n'
                                 'func back(ch: shared Channel[shared Acc]) {\n    val t = spawn("t") { return hpeek() }\n    println("{go(ch)} {await t}")\n}\n' + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(H.c)\nback(c)'), True),
    # (An error that `try` hands out of a lambda.)
    'field_left_by_an_error': ('enum Bad { Bad(shared Acc) }\nfunc chk(a: shared Acc) -> Result[Int, Bad] { return Result.Err(Bad.Bad(a)) }\nfunc go(m: shared Msg) -> Int { return work(m.a) }\n' + main_of('val c = shared Msg(shared Acc(1))\nval rs = [1].map(func(i: Int) -> Result[Int, Bad] {\n    val a = c.a\n    val n = try chk(a)\n    return Result.Ok(n)\n})\nfor r in rs {\n    match r {\n        Result.Ok(n) -> { println("{n}") }\n        Result.Err(e) -> { match e { Bad.Bad(x) -> { add(x) } } }\n    }\n}\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'sent_in_a_list_method': (GO + main_of(
        'val c = shared Channel[shared Acc](4)\nval js = [shared Acc(1), shared Acc(2)]\njs.forEach(func(j: shared Acc) { c.send(j) })\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), False),
    'added_in_a_list_method': (GO + main_of(
        'val c = shared Channel[shared Acc](4)\nval js = [shared Acc(1)]\njs.forEach(func(j: shared Acc) {\n    add(j)\n    c.send(j)\n})\nvar z = 0\nval t = spawn("t") { return go(c) }\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    # (No channel: a function that makes an object, given to one that uses it.)
    'made_by_a_function_given': ('func ap2(f: func(shared Acc) -> Void, k: func() -> shared Acc) { f(k()) }\nfunc fresh() -> shared Acc { return shared Acc(1) }\nfunc up(a: shared Acc) { a.v += 1 }\n' + main_of(
        'val g = cur\nval t = spawn("t") { return look(g) }\nap2(up, fresh)\nprintln("{await t}")'), False),
    'received_by_a_function_given': ('val CH = shared Channel[shared Acc](1)\nfunc ap2(f: func(shared Acc) -> Void, k: func() -> shared Acc) { f(k()) }\nfunc from_ch() -> shared Acc { return CH.recv() }\nfunc up(a: shared Acc) { println("{work(a)}") }\n' + main_of(
        'CH.send(cur)\nvar z = 0\nval t = spawn("t") {\n    ap2(up, from_ch)\n    return 1\n}\n' + BUSY + 'println("{await t} {z >= 0}")'), True),
    'two_workers': (GO + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(shared Acc(1))\nc.send(shared Acc(2))\nval t = spawn("t") { return go(c) }\nval u = spawn("u") { return go(c) }\nprintln("{await t} {await u}")'), False),
    'two_workers_and_a_reader': (GO + main_of(
        'val c = shared Channel[shared Acc](2)\nc.send(shared Acc(1))\nc.send(shared Acc(2))\nvar z = 0\nval t = spawn("t") { return go(c) }\nval u = spawn("u") { return go(c) }\n' + BUSY + 'println("{await t} {await u} {z >= 0}")'), False),
}
# The ways for a local of the code beside the task to have the global's object
# `h`, sent by a callee, so that nothing else refuses the program.
LOCALS = {
    'initialized': 'val h = cur', 'assigned': 'var h = shared Acc(0)\nh = cur',
    'tuple': 'val (h, n) = (cur, 1)\nprintln("{n}")', 'list': 'val l = [cur]\nval h = l[0]',
    'pushed': 'var l: [shared Acc] = []\nl.push(cur)\nval h = l[0]', 'loaded': 'var h = shared Acc(0)\nld(h)',
    'handed': 'val h = hand()', 'by_pattern': 'val e = Has.One(cur)\nmatch e {\n    Has.One(h) -> { BODY }\n    else -> { }\n}',
    'alias': 'val b = shared Msg(shared Acc(1))\nval b2 = b\nputm(b2)\nval h = b.a',
    'alias_in_a_list': 'val b = shared Msg(shared Acc(1))\nval l = [b]\nfor x in l { putm(x) }\nval h = b.a',
    'reply_filled': 'val back = shared Channel[shared Acc](1)\nfill_up(back)\nval h: shared Acc = back.recv()',
    'lambda_given': 'val b = shared Msg(shared Acc(1))\nwith_cur(func(x: shared Acc) { b.a = x })\nval h = b.a',
    'error': 'val b = shared Msg(shared Acc(1))\nmatch again() {\n    Result.Ok(n) -> { println("{n}") }\n    Result.Err(e) -> { match e { Bad.Bad(x) -> { b.a = x } } }\n}\nval h = b.a',
    'own_alias': 'val b = shared Msg(shared Acc(1))\nval b2 = b\nb2.a = shared Acc(2)\nval h = b.a',
    'own': 'val h = shared Acc(cur.v)', 'own_list': 'val l = [shared Acc(1)]\nval h = l[0]',
    'own_made': 'val h = fresh()', 'reply': 'val back = shared Channel[shared Acc](1)\nback.send(shared Acc(1))\nval h: shared Acc = back.recv()',
}
# Every take is crossed with these; the other uses and origins with two takes.
FEW_USES = ('writes', 'reads')
FEW_ORIGINS = ('added', 'named')
FULL = ('recv', 'field')


def cells():
    out = {}
    for t in TAKES:
        for u in USES:
            for o in ORIGINS:
                for b in BESIDE:
                    if t not in FULL and (u not in FEW_USES or o not in FEW_ORIGINS):
                        continue
                    # (A use of a name after it was sent is refused by the
                    # rule for a send, whatever the receiver does.)
                    if (o == 'added_after' or t == 'left_in_self') and o != 'named' and not (USES[u][1] or BESIDE[b][1]):
                        continue
                    out[f'{t}.{u}.{o}.{b}'] = (program_of(t, u, o, b), ORIGINS[o][2] and (USES[u][1] or BESIDE[b][1]))
    for name, before in LOCALS.items():
        body = f'val t = spawn("t") {{ return go(c) }}\nfor i in range({N}) {{ h.v += 1 }}\nprintln("{{await t}} {{h.v > 0}}")'
        text = before.replace('BODY', body.replace('\n', '\n        ')) if 'BODY' in before else before + '\n' + body
        out[f'beside_{name}'] = (HEAD + GO + 'enum Has {\n    One(shared Acc),\n    Two\n}\nfunc fill_up(ch: shared Channel[shared Acc]) { ch.send(cur) }\n'
                                 'func ld(var h: shared Acc) { h = cur }\nfunc hand() -> shared Acc { return cur }\nfunc fresh() -> shared Acc { return shared Acc(3) }\n'
                                 'func putm(b: shared Msg) { b.a = cur }\nfunc with_cur(f: func(shared Acc) -> Void) {\n    val x = cur\n    f(x)\n}\nenum Bad {\n    Bad(shared Acc)\n}\n'
                                 'func got() -> Result[Int, Bad] { return Result.Err(Bad.Bad(cur)) }\nfunc again() -> Result[Int, Bad] {\n    val n = try got()\n    return Result.Ok(n)\n}\n'
                                 + main_of('val c = shared Channel[shared Acc](2)\nfill_up(c)\n' + text),
                                 not (name.startswith('own') or name == 'reply'))
    for name, (text, races) in MORE.items():
        out[name] = (HEAD + text, races)
    return out


# Refused though correct (#3873): the proof that an object is the function's own
# does not follow what a function value returns. The same programs with a field
# in place of the channel are refused as well. A cell that is accepted is to be
# taken off.
UNPROVEN = ('function_returns_it.*.named.*', 'function_returns_it_there.*.named.*', 'mapped.*.named.*')


def refused_though_correct(name):
    # (Two reads need no proof.)
    return any(fnmatch.fnmatch(name, p) for p in UNPROVEN) and not name.endswith('.reads.named.peek')


def tsan(iron, path, races):
    exe = path[:-5]
    env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0', TSAN_OPTIONS='exitcode=66')
    b = subprocess.run([iron, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True, env=env,
                       timeout=300)
    if b.returncode:
        return 'does not build: ' + (b.stdout + b.stderr)[:600]
    said = ''
    for _ in range(3):
        r = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=120)
        said += r.stdout + r.stderr
        if ('data race' in said) or (r.returncode and not races):
            break
    os.unlink(exe)
    if races != ('data race' in said):
        return 'no race reported' if races else said[:900]
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--part', default='1/1')
    ap.add_argument('--modes', default='on,strict,off')
    ap.add_argument('--keep')
    ap.add_argument('--tsan', action='store_true')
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
            if args.tsan:
                checks[0] += 1
                said = tsan(ironc, path, races)
                return [f'{name} (run): {said}'] if said else []
            wrong = []
            for mode in args.modes.split(','):
                # (With the checker off the rule does not run: a few show
                # that nothing else refuses the program.)
                if mode == 'off' and name.count('.') and not name.endswith('.writes.added.peek'):
                    continue
                checks[0] += 1
                r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True,
                                   timeout=120)
                said = r.stdout + r.stderr
                must = (races or refused_though_correct(name)) and mode != 'off'
                if not (('error[E0379]' in said or 'error[E0380]' in said) if must else r.returncode == 0):
                    wrong.append(f'{name} ({mode}): expected {"E0379" if must else "accepted"}, '
                                 f'exit {r.returncode}\n{said[:600]}')
            return wrong

        with ThreadPoolExecutor(args.j) as spare:
            bad = [w for ws in spare.map(check, todo.items()) for w in ws]
    for w in bad:
        print(w)
    print(f'{len(todo)} programs, {checks[0]} checks, {len(bad)} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
