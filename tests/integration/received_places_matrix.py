#!/usr/bin/env python3
"""Where an object out of a channel meets another use of it (#3968, #4015).

received_object_matrix.py has a task beside a use of a global's object, in one
function. Here the two stand elsewhere: in two turns of a parallel `for`, in a
task that a callee left running and beside its call, in a function that has one
of them from its caller, or in a function that is given to a callee or to a
method of a list. Every program is a place (PLACES), a way for the
function to take the object (TAKES of that file), and which side writes. Each
is there with the object that is on the channel (`same`), where it must be
E0379, and with another one on the channel (`new`), where it must be accepted.
MORE holds the programs outside the table.

Usage: received_places_matrix.py BUILD_DIR [-j N] [--part K/N] [--modes M,..] [--keep DIR] [--tsan] [CELL...]
       CELL is PLACE.TAKE.WHO.OBJECT, where any part may be `*`, or the name of
       one of MORE. --keep writes every program there, racing ones as bad_*.iron
       and the others as ok_*.iron. --tsan builds each with the checker off and
       runs it under ThreadSanitizer instead, which must report the racing ones
       and nothing else.
"""
import argparse
import fnmatch
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from received_object_matrix import N, TAKES, indent  # noqa: E402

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
func peek() -> Int {{
    var s = 0
    for i in range({N}) {{ s += cur.v }}
    return s
}}
func work(a: shared Acc) -> Int {{
    for i in range({N}) {{ a.v += 1 }}
    return a.v
}}
func look(a: shared Acc) -> Int {{
    var s = 0
    for i in range({N}) {{ s += a.v }}
    return s
}}
func put(ch: shared Channel[shared Acc], a: shared Acc) {{ ch.send(a) }}
func take_one(ch: shared Channel[shared Acc]) -> shared Acc {{ return ch.recv() }}
'''
# (Only where it is called: a turn may not call `peek` when some function
# changes the object of `cur`, whatever is on the channel.)
FIRE = f'''func fire() -> Int {{
    for i in range({N}) {{ cur.v += 1 }}
    return 1
}}
'''
CH = 'ch: shared Channel[shared Acc]'
START = f'func start({CH}) -> Task[Int] {{\n    val w = spawn("w") {{ return go(ch) }}\n    return w.take()\n}}\n'
GIVEN = 'func both(f: func() -> Int) {\n    val t = spawn("t") { return GLOBAL }\n    println("{f()} {await t}")\n}\n'
EACH = f'func run({CH})'
# name: (what is declared, the body of main after SEND). GLOBAL is the call that
# uses the object of `cur`, OBJ(g) the use of the parameter `g`.
PLACES = {
    'turns': ('', 'for k in range(2) parallel {\n    if k == 0 { println("{go(c)}") } else { println("{GLOBAL}") }\n}'),
    'turns_by_name': ('', 'for k in range(2) parallel {\n    if k == 0 { println("{go(c)}") } else {\n        val h = cur\n        println("{OBJ(h)}")\n    }\n}'),
    'turns_in_a_lambda': ('', 'val f = func() {\n    for k in range(2) parallel {\n        if k == 0 { println("{go(c)}") } else { println("{GLOBAL}") }\n    }\n}\nf()'),
    'turns_over_a_list': ('', 'val l = [0, 1]\nfor k in l parallel {\n    if k == 0 { println("{go(c)}") } else { println("{GLOBAL}") }\n}'),
    'task_of_a_turn': ('', 'for k in range(2) parallel {\n    if k == 0 {\n        val t = spawn("t") { return go(c) }\n        println("{await t}")\n    } else { println("{GLOBAL}") }\n}'),
    'turns_start_by_callee': (START, 'for k in range(2) parallel {\n    if k == 0 {\n        val t = start(c)\n        println("{await t}")\n    } else { println("{GLOBAL}") }\n}'),
    'turns_param': (f'func both({CH}, g: shared Acc) {{\n    for k in range(2) parallel {{\n        if k == 0 {{ println("{{go(ch)}}") }} else {{ println("{{OBJ(g)}}") }}\n    }}\n}}\n', 'both(c, cur)'),
    'callee_task': (START, 'val t = start(c)\nprintln("{GLOBAL} {await t}")'),
    'callee_task_named': (START, 'val h = cur\nval t = start(c)\nprintln("{OBJ(h)} {await t}")'),
    'callee_of_callee': (START + f'func start2({CH}) -> Task[Int] {{ return start(ch) }}\n', 'val t = start2(c)\nprintln("{GLOBAL} {await t}")'),
    'callee_leaves_it': (f'func start({CH}, var jobs: [Task[Int]]) {{\n    val w = spawn("w") {{ return go(ch) }}\n    jobs.push(w.take())\n}}\n',
                         'var jobs: [Task[Int]] = []\nstart(c, jobs)\nval z = GLOBAL\nprintln("{z} {await jobs[0]}")'),
    'lambda_task': ('', 'val s = func() -> Task[Int] {\n    val w = spawn("w") { return go(c) }\n    return w.take()\n}\nval t = s()\nprintln("{GLOBAL} {await t}")'),
    'method_task': (f'object Crew {{\n    val ch: shared Channel[shared Acc]\n    init({CH}) {{ self.ch = ch }}\n    func start() -> Task[Int] {{\n        val q = self.ch\n        val w = spawn("w") {{ return go(q) }}\n        return w.take()\n    }}\n}}\n',
                    'var p = Crew(c)\nval t = p.start()\nprintln("{GLOBAL} {await t}")'),
    'interface_task': (f'interface Starts {{\n    func start({CH}) -> Task[Int]\n}}\nobject S1 impl Starts {{\n    val k: Int\n    init() {{ self.k = 1 }}\n    func start({CH}) -> Task[Int] {{\n        val w = spawn("w") {{ return go(ch) }}\n        return w.take()\n    }}\n}}\nfunc pick() -> Starts {{ return S1() }}\n',
                       'var p = pick()\nval t = p.start(c)\nprintln("{GLOBAL} {await t}")'),
    'function_value_task': (START + 'func run(f: func(shared Channel[shared Acc]) -> Task[Int], ch: shared Channel[shared Acc]) {\n    val t = f(ch)\n    println("{GLOBAL} {await t}")\n}\n', 'run(start, c)'),
    'bound_function_task': (START, 'val f = start\nval t = f(c)\nprintln("{GLOBAL} {await t}")'),
    'callee_takes_it_by_name': (f'func start({CH}) -> Task[Int] {{\n    val w = spawn("w") {{\n        val a: shared Acc = ch.recv()\n        return TAKEN(a)\n    }}\n    return w.take()\n}}\n',
                                'val t = start(c)\nprintln("{GLOBAL} {await t}")'),
    'callee_takes_it_before': (f'func start({CH}) -> Task[Int] {{\n    val a = take_one(ch)\n    val w = spawn("w") {{ return TAKEN(a) }}\n    return w.take()\n}}\n',
                               'val t = start(c)\nprintln("{GLOBAL} {await t}")'),
    'caller_takes_it_by_name': ('func start() -> Task[Int] {\n    val w = spawn("w") { return GLOBAL }\n    return w.take()\n}\n',
                                'val t = start()\nval a = take_one(c)\nprintln("{TAKEN(a)} {await t}")'),
    'turns_of_callers_channel': (f'func run({CH}) {{\n    for k in range(2) parallel {{\n        if k == 0 {{ println("{{go(ch)}}") }} else {{ println("{{GLOBAL}}") }}\n    }}\n}}\n', 'run(c)'),
    'task_of_callers_channel': (START + f'func run({CH}) {{\n    val t = start(ch)\n    println("{{GLOBAL}} {{await t}}")\n}}\nfunc run2({CH}) {{ run(ch) }}\n', 'run2(c)'),
    'task_of_callers_service': ('object Srv {\n    val ch: shared Channel[shared Acc]\n    init(ch: shared Channel[shared Acc]) { self.ch = ch }\n    func start() -> Task[Int] {\n        val q = self.ch\n        val w = spawn("w") { return go(q) }\n        return w.take()\n    }\n}\nfunc run(s: shared Srv) {\n    val t = s.start()\n    println("{GLOBAL} {await t}")\n}\n', 'run(shared Srv(c))'),
    'function_in_a_field': (START + f'object Fh {{\n    val f: func(shared Channel[shared Acc]) -> Task[Int]\n    init(f: func(shared Channel[shared Acc]) -> Task[Int]) {{ self.f = f }}\n}}\n', 'val h = Fh(start)\nval t = h.f(c)\nprintln("{GLOBAL} {await t}")'),
    'param_function': (f'func use_cur() -> Int {{ return GLOBAL }}\nfunc both({CH}, f: func() -> Int) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{f()}} {{await t}}")\n}}\n', 'both(c, use_cur)'),
    'param_lambda': (f'func both({CH}, f: func() -> Int) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{f()}} {{await t}}")\n}}\n', 'val h = cur\nboth(c, func() -> Int { return OBJ(h) })'),
    'param_put_in_another': (f'func both({CH}, m: shared Msg, g: shared Acc) {{\n    m.a = g\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(m.a)}} {{await t}}")\n}}\n', 'both(c, shared Msg(shared Acc(1)), cur)'),
    'param_put_by_a_callee': (f'func setm(m: shared Msg, g: shared Acc) {{ m.a = g }}\nfunc both({CH}, m: shared Msg) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(m.a)}} {{await t}}")\n}}\nfunc top({CH}, m: shared Msg, g: shared Acc) {{\n    setm(m, g)\n    both(ch, m)\n}}\n', 'top(c, shared Msg(shared Acc(1)), cur)'),
    'param_of_an_outer_lambda': ('', 'val outer = func(g: shared Acc) {\n    val inner = func() {\n        val t = spawn("t") { return go(c) }\n        println("{OBJ(g)} {await t}")\n    }\n    inner()\n}\nouter(cur)'),
    'callee_task_param': (START + f'func both({CH}, g: shared Acc) {{\n    val t = start(ch)\n    println("{{OBJ(g)}} {{await t}}")\n}}\n', 'both(c, cur)'),
    'param': (f'func both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(g)}} {{await t}}")\n}}\n', 'both(c, cur)'),
    'param_in_place': (f'func both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return go(ch) }}\n    var s = 0\n    for i in range({N}) {{ PLACE(g) }}\n    println("{{await t}} {{s}}")\n}}\n', 'both(c, cur)'),
    'param_handed_on': (f'func both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(g)}} {{await t}}")\n}}\nfunc hand({CH}, h: shared Acc) {{ both(ch, h) }}\nfunc top({CH}) {{ hand(ch, cur) }}\n', 'top(c)'),
    'param_renamed': (f'func both({CH}, g: shared Acc) {{\n    val h = g\n    val q = ch\n    val t = spawn("t") {{ return go(q) }}\n    println("{{OBJ(h)}} {{await t}}")\n}}\n', 'both(c, cur)'),
    'param_holds_it': (f'func both({CH}, m: shared Msg) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(m.a)}} {{await t}}")\n}}\n', 'both(c, shared Msg(cur))'),
    'param_list': (f'func both({CH}, l: [shared Acc]) {{\n    val t = spawn("t") {{ return go(ch) }}\n    for a in l {{ println("{{OBJ(a)}}") }}\n    println("{{await t}}")\n}}\n', 'both(c, [cur])'),
    'param_from_a_local': (f'func both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(g)}} {{await t}}")\n}}\n', 'val h = cur\nboth(c, h)'),
    'param_from_a_getter': (f'func get_cur() -> shared Acc {{ return cur }}\nfunc both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{OBJ(g)}} {{await t}}")\n}}\n', 'both(c, get_cur())'),
    'param_in_the_task': (f'func both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return OBJ(g) }}\n    println("{{go(ch)}} {{await t}}")\n}}\n', 'both(c, cur)'),
    'param_in_a_callee_task': (f'func start(g: shared Acc) -> Task[Int] {{\n    val w = spawn("w") {{ return OBJ(g) }}\n    return w.take()\n}}\n', 'val t = start(cur)\nprintln("{go(c)} {await t}")'),
    'global_in_a_callee_task': ('func start() -> Task[Int] {\n    val w = spawn("w") { return GLOBAL }\n    return w.take()\n}\n', 'val t = start()\nprintln("{go(c)} {await t}")'),
    'param_of_a_lambda': ('', 'val both = func(g: shared Acc) {\n    val t = spawn("t") { return go(c) }\n    println("{OBJ(g)} {await t}")\n}\nboth(cur)'),
    'service': (f'object Srv {{\n    val ch: shared Channel[shared Acc]\n    val g: shared Acc\n    init({CH}, g: shared Acc) {{\n        self.ch = ch\n        self.g = g\n    }}\n    func both() {{\n        val q = self.ch\n        val t = spawn("t") {{ return go(q) }}\n        println("{{OBJ(self.g)}} {{await t}}")\n    }}\n}}\n', 'val s = shared Srv(c, cur)\ns.both()'),
    # A function that the caller gives takes the object (#4015).
    'given': (GIVEN, 'both(func() -> Int { return go(c) })'),
    'given_by_name': (GIVEN, 'val f = func() -> Int { return go(c) }\nboth(f)'),
    'given_on': (GIVEN + 'func top(f: func() -> Int) { both(f) }\n', 'top(func() -> Int { return go(c) })'),
    'given_to_a_callee': ('func ap(f: func() -> Int) -> Int { return f() }\n' + GIVEN.replace('f()}', 'ap(f)}'), 'both(func() -> Int { return go(c) })'),
    'given_to_the_task': ('func both(f: threadsafe func() -> Int) {\n    val t = spawn("t") { return f() }\n    println("{GLOBAL} {await t}")\n}\n', 'both(func() -> Int { return go(c) })'),
    'given_to_a_left_task': ('func begin(f: threadsafe func() -> Int) -> Task[Int] {\n    val w = spawn("w") { return f() }\n    return w.take()\n}\n', 'val t = begin(func() -> Int { return go(c) })\nprintln("{GLOBAL} {await t}")'),
    'given_to_turns': ('func both(f: threadsafe func() -> Int) {\n    for k in range(2) parallel {\n        if k == 0 { println("{f()}") } else { println("{GLOBAL}") }\n    }\n}\n', 'both(func() -> Int { return go(c) })'),
    'given_beside_a_param': ('func both(f: func() -> Int, g: shared Acc) {\n    val t = spawn("t") { return f2() }\n    println("{f()} {await t} {g.v * 0}")\n}\nfunc f2() -> Int { return GLOBAL }\n', 'both(func() -> Int { return go(c) }, shared Acc(3))'),
    'given_the_object_too': (START + 'func both(f: threadsafe func() -> Int, g: shared Acc) {\n    val t = spawn("t") { return f() }\n    println("{OBJ(g)} {await t}")\n}\n', 'both(func() -> Int { return go(c) }, cur)'),
    'given_beside_a_callee_task': ('func sp() -> Task[Int] {\n    val w = spawn("w") { return GLOBAL }\n    return w.take()\n}\nfunc both(f: func() -> Int) {\n    val t = sp()\n    println("{f()} {await t}")\n}\n', 'both(func() -> Int { return go(c) })'),
    'given_to_a_method': ('object Rn {\n    var n: Int\n    init() { self.n = 0 }\n    func both(f: func() -> Int) {\n        val t = spawn("t") { return GLOBAL }\n        self.n = f()\n        println("{await t}")\n    }\n}\n', 'var r = Rn()\nr.both(func() -> Int { return go(c) })'),
    # A function given by name to a method of a list takes it, or starts the task (#4015).
    'each': (START + EACH + ' {\n    val t = start(ch)\n    println("{GLOBAL} {await t}")\n}\n', 'val l = [c]\nl.forEach(run)'),
    'each_map': (START + EACH + ' -> Int {\n    val t = start(ch)\n    println("{GLOBAL} {await t}")\n    return 1\n}\n', 'val l = [c]\nval m = l.map(run)\nprintln("{m.len()}")'),
    'each_filter': (START + EACH + ' -> Bool {\n    val t = start(ch)\n    println("{GLOBAL} {await t}")\n    return true\n}\n', 'val l = [c]\nval m = l.filter(run)\nprintln("{m.len()}")'),
    'each_reduce': (START + EACH.replace('(', '(n: Int, ') + ' -> Int {\n    val t = start(ch)\n    println("{GLOBAL} {await t}")\n    return n\n}\n', 'val l = [c]\nprintln("{l.reduce(0, run)}")'),
    'each_starts': (START, 'val l = [c]\nval ts = l.map(start)\nval z = GLOBAL\nfor t in ts { println("{z} {await t}") }'),
    'each_of_a_param': (START + EACH + ' {\n    val t = start(ch)\n    println("{GLOBAL} {await t}")\n}\nfunc ev(l: [shared Channel[shared Acc]]) { l.forEach(run) }\n', 'ev([c])'),
    'each_by_a_param': (START + EACH + ' {\n    val t = start(ch)\n    println("{GLOBAL} {await t}")\n}\nfunc ev(l: [shared Channel[shared Acc]], f: func(shared Channel[shared Acc]) -> Void) { l.forEach(f) }\n', 'ev([c], run)'),
}
# Their task takes the object itself, and calls nothing of TAKES.
BY_NAME = ('callee_takes_it_by_name', 'callee_takes_it_before', 'caller_takes_it_by_name')
# (Those whose call is `go(c)`; the others make their own service.)
WAYS = [t for t, (_, call) in TAKES.items() if call == 'go(c)']
FEW = ('recv', 'handed_out', 'next')
EVERY = ('turns', 'callee_task', 'param')
# What each side does: the taker, the other one.
WHO = {'both_write': (True, True), 'taker_writes': (True, False), 'other_writes': (False, True), 'none': (False, False)}
SEND = {'same': 'c.send(cur)', 'new': 'c.send(shared Acc(1))'}


def fill(text, writes):
    text = text.replace('GLOBAL', 'fire()' if writes else 'peek()').replace('OBJ(', 'work(' if writes else 'look(')
    return text.replace('PLACE(g)', 'g.v += 1' if writes else 's += g.v')


def program_of(place, take, who, sent):
    taker, other = WHO[who]
    decls, body = PLACES[place]
    decls, body = (x.replace('TAKEN(', 'work(' if taker else 'look(') for x in (decls, body))
    use = 'return work(a)' if taker else 'return look(a)'
    # (`put` sends it, or the rule for a send has a say.)
    send = SEND[sent].replace('c.send(', 'put(c, ')
    return (HEAD + (FIRE if other else '') + TAKES[take][0].replace('USE', use) + fill(decls, other) + 'func main() {\n'
            + indent('val c = shared Channel[shared Acc](4)\n' + send + '\n' + fill(body, other)) + '}\n')


def main_of(text):
    return 'func main() {\n' + indent(text) + '}\n'


GO = TAKES['recv'][0].replace('USE', 'return work(a)')
BOTH = PLACES['param'][0].replace('OBJ(g)', 'work(g)')
HIT = (f'patch object Acc {{\n    func hit({CH}) {{\n        val t = spawn("t") {{ return go(ch) }}\n        for i in range({N}) {{ self.v += 1 }}\n'
       '        println("{await t} {self.v}")\n    }\n}\n')
INIT = (f'object Srv {{\n    var jobs: [Task[Int]]\n    init({CH}) {{\n        self.jobs = []\n        val w = spawn("w") {{ return go(ch) }}\n'
        '        self.jobs.push(w.take())\n    }\n    func stop() { println("{await self.jobs[0]}") }\n}\n')
NEW = 'val c = shared Channel[shared Acc](4)\n'
GIVEN2 = ('func both(f: func() -> Int, g: threadsafe func() -> Int) {\n    val t = spawn("t") { return g() }\n'
          '    println("{f()} {await t}")\n}\n')
LOCKED = 'func() -> Int {\n    val k = %s.lock()\n    return %s\n}'
LOCKS = ('val GL = shared Mutex(0)\nfunc locked() -> Int {\n    val g = GL.lock()\n    return peek()\n}\n'
         f'func lgo({CH}) -> Int {{\n    val g = GL.lock()\n    return go(ch)\n}}\n')
STARTED = NEW + 'put(c, cur)\nval l = [c]\nval ts = l.map(start)\n'
# Programs outside the table. name: (after HEAD, does it race)
MORE = {
    'pool_of_turns': (GO + main_of(NEW + 'for i in range(4) { c.send(shared Acc(i)) }\nfor k in range(4) parallel { println("{go(c)}") }'), False),
    'turns_under_one_lock': (GO + main_of(NEW + 'c.send(cur)\nval m = shared Mutex(0)\nfor k in range(2) parallel {\n    val g = m.lock()\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), False),
    'turns_under_a_lock_of_each': (GO + main_of(NEW + 'c.send(cur)\nfor k in range(2) parallel {\n    val m = shared Mutex(0)\n    val g = m.lock()\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), True),
    'turns_under_a_lock_of_a_list': (GO + main_of(NEW + 'c.send(cur)\nval ms = [shared Mutex(0), shared Mutex(1)]\nfor m in ms parallel {\n    val g = m.lock()\n    if g.get() == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), True),
    'turns_under_a_lock_a_lambda_is_given': (GO + main_of(NEW + 'c.send(cur)\nval ms = [shared Mutex(0), shared Mutex(1)]\nval f: threadsafe func(shared Mutex[Int], Int) -> Void = func(m: shared Mutex[Int], k: Int) -> Void {\n    val g = m.lock()\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}\nfor k in range(2) parallel { f(ms[k], k) }'), True),
    'left_with_and_without_the_lock': (GO + 'val GL = shared Mutex(0)\n' + f'func start({CH}, var jobs: [Task[Int]]) {{\n    val a = spawn("a") {{\n        val k = GL.lock()\n        return go(ch)\n    }}\n    jobs.push(a.take())\n    val b = spawn("b") {{ return go(ch) }}\n    jobs.push(b.take())\n}}\n'
                                       + main_of(NEW + 'put(c, shared Acc(1))\nput(c, cur)\nvar jobs: [Task[Int]] = []\nstart(c, jobs)\nif true {\n    val k = GL.lock()\n    println("{peek()}")\n}\nprintln("{await jobs[0]} {await jobs[1]}")'), True),
    'left_with_a_lock_it_is_given': (GO + f'func start({CH}, m: shared Mutex[Int]) -> Task[Int] {{\n    val a = spawn("a") {{\n        val k = m.lock()\n        return go(ch)\n    }}\n    return a.take()\n}}\n'
                                     + main_of(NEW + 'put(c, cur)\nval m = shared Mutex(0)\nval t = start(c, m)\nif true {\n    val k = m.lock()\n    println("{peek()}")\n}\nprintln("{await t}")'), False),
    'left_with_another_lock': (GO + f'func start({CH}, m: shared Mutex[Int]) -> Task[Int] {{\n    val a = spawn("a") {{\n        val k = m.lock()\n        return go(ch)\n    }}\n    return a.take()\n}}\n'
                               + main_of(NEW + 'put(c, cur)\nval m = shared Mutex(0)\nval n = shared Mutex(0)\nval t = start(c, n)\nif true {\n    val k = m.lock()\n    println("{peek()}")\n}\nprintln("{await t}")'), True),
    'left_with_the_lock_of_a_round': (GO + f'func start({CH}, m: shared Mutex[Int], var jobs: [Task[Int]]) {{\n    val a = spawn("a") {{\n        val k = m.lock()\n        return go(ch)\n    }}\n    jobs.push(a.take())\n}}\n'
                                      + main_of(NEW + 'put(c, cur)\nput(c, shared Acc(1))\nvar jobs: [Task[Int]] = []\nfor m in [shared Mutex(0), shared Mutex(1)] {\n    start(c, m, jobs)\n    val k = m.lock()\n    println("{peek()}")\n}\nprintln("{await jobs[0]} {await jobs[1]}")'), True),
    'turns_under_a_lock_of_a_callee': (GO + 'val GL = shared Mutex(0)\nfunc locked() -> Int {\n    val g = GL.lock()\n    return peek()\n}\n'
                                       + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    if k == 0 {\n        val g = GL.lock()\n        println("{go(c)}")\n    } else { println("{locked()}") }\n}'), False),
    'turns_of_a_global_service': (GO + 'val SV = shared Channel[shared Acc](4)\nfunc submit(v: Int) { SV.send(shared Acc(v)) }\n'
                                  + main_of('submit(3)\nfor k in range(2) parallel {\n    if k == 0 { println("{go(SV)}") } else { println("{peek()}") }\n}'), False),
    'global_channel_turns_in_sight': (GO + 'val CHAN = shared Channel[shared Acc](2)\n' + main_of('CHAN.send(cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{go(CHAN)}") } else { println("{peek()}") }\n}'), True),
    'left_with_the_lock': (GO + 'val GL = shared Mutex(0)\n' + f'func start({CH}) -> Task[Int] {{\n    val a = spawn("a") {{\n        val k = GL.lock()\n        return go(ch)\n    }}\n    return a.take()\n}}\n'
                           + main_of(NEW + 'put(c, cur)\nval t = start(c)\nif true {\n    val k = GL.lock()\n    println("{peek()}")\n}\nprintln("{await t}")'), False),
    'lock_of_another_run': (GO + f'func start({CH}, n: Int) -> Task[Int] {{\n    val m = shared Mutex(0)\n    if n > 0 {{\n        val t = start(ch, n - 1)\n        if true {{\n            val k = m.lock()\n            println("{{peek()}}")\n        }}\n        println("{{await t}}")\n    }}\n    val w = spawn("w") {{\n        val k = m.lock()\n        return go(ch)\n    }}\n    return w.take()\n}}\n'
                            + main_of(NEW + 'put(c, cur)\nput(c, shared Acc(1))\nval t = start(c, 1)\nprintln("{await t}")'), True),
    'workers_that_take_by_name': (f'func start({CH}) -> Task[Int] {{\n    val w = spawn("w") {{\n        val a: shared Acc = ch.recv()\n        return work(a)\n    }}\n    return w.take()\n}}\n'
                                  + main_of(NEW + 'put(c, shared Acc(1))\nput(c, shared Acc(2))\nval t = start(c)\nval u = start(c)\nprintln("{await t} {await u} {peek()}")'), False),
    'after_the_turns': (GO + main_of(NEW + 'c.send(cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{go(c)}") }\n}\nprintln("{peek()}")'), False),
    'sent_to_a_global_after_the_turns': (GO + 'func add(a: shared Acc) { cur = a }\n' + main_of(NEW + 'c.send(shared Acc(1))\nc.send(shared Acc(2))\nval t = spawn("t") { return go(c) }\nprintln("{await t}")\nval q: shared Acc = c.recv()\nadd(q)\nprintln("{peek()}")'), False),
    'channel_of_the_turn': (GO + main_of('for k in range(2) parallel {\n    val c = shared Channel[shared Acc](1)\n    c.send(shared Acc(1))\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), False),
    'channel_of_the_turn_same': (GO + main_of('for k in range(2) parallel {\n    val c = shared Channel[shared Acc](1)\n    put(c, cur)\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), True),
    'global_channel_turns': (GO + 'val CHAN = shared Channel[shared Acc](2)\nfunc serve() -> Int { return go(CHAN) }\n' + main_of('CHAN.send(cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{serve()}") } else { println("{peek()}") }\n}'), True),
    'callee_awaits': (GO + f'func run({CH}) -> Int {{\n    val t = spawn("t") {{ return go(ch) }}\n    return await t\n}}\n' + main_of(NEW + 'c.send(cur)\nprintln("{run(c)}")\nprintln("{peek()}")'), False),
    'awaited_first': (GO + START + main_of(NEW + 'c.send(cur)\nval t = start(c)\nprintln("{await t}")\nprintln("{peek()}")'), False),
    'lambda_awaited_first': (GO + main_of(NEW + 'c.send(cur)\nval s = func() -> Task[Int] {\n    val w = spawn("w") { return go(c) }\n    return w.take()\n}\nval t = s()\nprintln("{await t}")\nprintln("{peek()}")'), False),
    'started_again': (GO + START + main_of(NEW + 'c.send(shared Acc(1))\nc.send(shared Acc(2))\nval t = start(c)\nval u = start(c)\nprintln("{await t} {await u}")'), False),
    'two_of_the_caller': (GO + BOTH + main_of(NEW + 'c.send(shared Acc(1))\nval o = shared Acc(2)\nboth(c, o)'), False),
    'new_given': (GO + BOTH + main_of(NEW + 'put(c, cur)\nboth(c, shared Acc(2))'), False),
    'copied_number_given': (GO + BOTH + main_of(NEW + 'put(c, cur)\nboth(c, shared Acc(cur.v))'), False),
    'used_after_the_await': (GO + f'func both({CH}, g: shared Acc) {{\n    val t = spawn("t") {{ return go(ch) }}\n    println("{{await t}} {{work(g)}}")\n}}\n' + main_of(NEW + 'put(c, cur)\nboth(c, cur)'), False),
    'published_after_the_call': (GO + BOTH + 'func add(a: shared Acc) { cur = a }\n' + main_of(NEW + 'c.send(shared Acc(1))\nc.send(shared Acc(2))\nboth(c, cur)\nval q: shared Acc = c.recv()\nadd(q)'), False),
    'method_of_the_object': (GO + HIT + main_of(NEW + 'put(c, cur)\ncur.hit(c)'), True),
    'method_of_another_object': (GO + HIT + main_of(NEW + 'put(c, shared Acc(3))\ncur.hit(c)'), False),
    'left_by_an_init': (GO + INIT + main_of(NEW + 'put(c, cur)\nvar s = Srv(c)\nval z = peek()\ns.stop()\nprintln("{z}")'), True),
    'left_by_an_init_new': (GO + INIT + main_of(NEW + 'put(c, shared Acc(1))\nvar s = Srv(c)\nval z = peek()\ns.stop()\nprintln("{z}")'), False),
    'given_and_used_later': (GO + 'func both(f: func() -> Int) {\n    val t = spawn("t") { return peek() }\n    println("{await t}")\n    println("{f()}")\n}\n' + main_of(NEW + 'put(c, cur)\nboth(func() -> Int { return go(c) })'), False),
    'given_another': (GO + 'func both(f: func() -> Int) {\n    val t = spawn("t") { return peek() }\n    println("{f()} {await t}")\n}\n' + main_of(NEW + 'put(c, cur)\nboth(func() -> Int { return 3 })\nprintln("{go(c)}")'), False),
    'given_two_that_take': (GO + GIVEN2 + main_of(NEW + 'put(c, shared Acc(1))\nput(c, shared Acc(2))\nboth(func() -> Int { return go(c) }, func() -> Int { return go(c) })'), False),
    'given_two': (GO + GIVEN2 + main_of(NEW + 'put(c, cur)\nboth(func() -> Int { return go(c) }, peek)'), True),
    'given_two_under_a_lock': (GO + GIVEN2 + main_of(NEW + 'put(c, cur)\nval m = shared Mutex(0)\nboth(' + LOCKED % ('m', 'go(c)') + ', ' + LOCKED % ('m', 'peek()') + ')'), False),
    'given_two_under_two_locks': (GO + GIVEN2 + main_of(NEW + 'put(c, cur)\nval m = shared Mutex(0)\nval n = shared Mutex(0)\nboth(' + LOCKED % ('m', 'go(c)') + ', ' + LOCKED % ('n', 'peek()') + ')'), True),
    'given_two_with_a_lock_around': (GO + GIVEN2 + main_of(NEW + 'put(c, cur)\nval m = shared Mutex(0)\nval k = m.lock()\nboth(func() -> Int { return go(c) }, func() -> Int { return peek() })'), True),
    'given_two_under_the_lock_of_a_round': (GO + GIVEN2 + main_of(NEW + 'put(c, cur)\nfor i in range(1) {\n    val m = shared Mutex(0)\n' + indent('both(' + LOCKED % ('m', 'go(c)') + ', ' + LOCKED % ('m', 'peek()') + ')') + '}'), False),
    'given_by_name_from_a_global': (GO + 'val CHAN = shared Channel[shared Acc](2)\nfunc serve() -> Int { return go(CHAN) }\n' + GIVEN2 + main_of('put(CHAN, cur)\nboth(serve, peek)'), True),
    'given_takes_in_place': (GIVEN2 + main_of(NEW + 'put(c, cur)\nboth(func() -> Int {\n    val a: shared Acc = c.recv()\n    return work(a)\n}, peek)'), True),
    'given_takes_in_place_new': (GIVEN2 + main_of(NEW + 'put(c, shared Acc(1))\nboth(func() -> Int {\n    val a: shared Acc = c.recv()\n    return work(a)\n}, peek)'), False),
    'each_task_awaited': (GO + START + main_of(STARTED + 'for t in ts { println("{await t}") }\nprintln("{peek()}")'), False),
    'each_task_awaited_by_index': (GO + START + main_of(STARTED + 'var s = 0\nfor i in range(ts.len()) { s += await ts[i] }\nprintln("{s} {peek()}")'), False),
    'some_tasks_awaited': (GO + START + main_of(STARTED + 'for i in range(ts.len()) { if i > 0 { println("{await ts[i]}") } }\nprintln("{peek()}")'), True),
    'tasks_awaited_to_a_break': (GO + START + main_of(STARTED + 'for i in range(ts.len()) {\n    if i == 0 { break }\n    println("{await ts[i]}")\n}\nprintln("{peek()}")'), True),
    'all_tasks_but_one_awaited': (GO + START + main_of(STARTED + 'for i in range(ts.len() - 1) { println("{await ts[i]}") }\nprintln("{peek()}")'), True),
    'task_taken_out_of_the_list': (GO + START + main_of(STARTED.replace('val ts', 'var ts') + 'val x = ts.pop()\nfor i in range(ts.len()) { println("{await ts[i]}") }\nprintln("{peek()} {await x}")'), True),
    'each_task_beside_the_next_element': (GO + START + 'func step({c}) -> Task[Int] {{\n    println("{{peek()}}")\n    return start(ch)\n}}\n'.format(c=CH) + main_of(NEW + 'put(c, cur)\nput(c, cur)\nval l = [c, c]\nval ts = l.map(step)\nfor t in ts { println("{await t}") }'), True),
    'each_task_beside_the_next_element_new': (GO + START + 'func step({c}) -> Task[Int] {{\n    println("{{peek()}}")\n    return start(ch)\n}}\n'.format(c=CH) + main_of(NEW + 'put(c, shared Acc(1))\nput(c, shared Acc(1))\nval l = [c, c]\nval ts = l.map(step)\nfor t in ts { println("{await t}") }'), False),
    'turns_with_a_lock_of_the_taker': (GO + LOCKS + '' + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{lgo(c)}") } else { println("{peek()}") }\n}'), True),
    'turns_with_a_lock_of_the_other': (GO + LOCKS + '' + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{go(c)}") } else { println("{locked()}") }\n}'), True),
    'turns_beside_another_lock': (GO + LOCKS + 'func note() {\n    val g = GL.lock()\n}\n' + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    note()\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), True),
    'turns_with_a_lock_in_both_callees': (GO + LOCKS + '' + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{lgo(c)}") } else { println("{locked()}") }\n}'), False),
    'turns_under_a_lock_of_a_field': (GO + LOCKS + 'object Bx {\n    val m: shared Mutex[Int]\n    init(m: shared Mutex[Int]) { self.m = m }\n}\n' + main_of(NEW + 'put(c, cur)\nval b = Bx(GL)\nfor k in range(2) parallel {\n    val g = b.m.lock()\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), False),
    'turns_under_a_lock_by_its_index': (GO + LOCKS + '' + main_of(NEW + 'put(c, cur)\nval ms = [GL]\nfor k in range(2) parallel {\n    val g = ms[0].lock()\n    if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n}'), False),
    'turns_given_a_lock_of_the_taker': (GO + LOCKS + 'func both(f: threadsafe func() -> Int) {\n    for k in range(2) parallel {\n        if k == 0 { println("{f()}") } else { println("{peek()}") }\n    }\n}\n' + main_of(NEW + 'put(c, cur)\nboth(func() -> Int { return lgo(c) })'), True),
    'turns_given_a_lock_in_both': (GO + LOCKS + 'func both(f: threadsafe func() -> Int) {\n    for k in range(2) parallel {\n        if k == 0 { println("{f()}") } else { println("{locked()}") }\n    }\n}\n' + main_of(NEW + 'put(c, cur)\nboth(func() -> Int { return lgo(c) })'), False),
    'turns_of_a_channel_a_callee_fills': (GO + 'val CHAN = shared Channel[shared Acc](2)\nfunc load() { CHAN.send(cur) }\n' + main_of('load()\nfor k in range(2) parallel {\n    if k == 0 { println("{go(CHAN)}") } else { println("{peek()}") }\n}'), True),
    'turns_in_a_helper_that_locks': (GO + LOCKS + 'func withl(f: func() -> Int) -> Int {\n    val k = GL.lock()\n    return f()\n}\n' + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    if k == 0 { println("{withl(func() -> Int { return go(c) })}") } else { println("{withl(func() -> Int { return peek() })}") }\n}'), False),
    'turns_with_a_lock_around_a_task': (GO + LOCKS + main_of(NEW + 'put(c, cur)\nfor k in range(2) parallel {\n    if k == 0 {\n        val g = GL.lock()\n        val t = spawn("t") { return go(c) }\n        println("{await t}")\n    } else {\n        val g = GL.lock()\n        println("{peek()}")\n    }\n}'), False),
    'given_kept_in_a_var': (GO + 'func both1(f: func() -> Int) {\n    var g = f\n    val t = spawn("t") { return peek() }\n    println("{g()} {await t}")\n}\n' + GIVEN2 + main_of(NEW + 'put(c, cur)\nboth1(func() -> Int { return go(c) })'), True),
    'given_kept_in_a_var_new': (GO + 'func both1(f: func() -> Int) {\n    var g = f\n    val t = spawn("t") { return peek() }\n    println("{g()} {await t}")\n}\n' + GIVEN2 + main_of(NEW + 'put(c, cur)\nboth1(func() -> Int { return 3 })'), False),
    'given_out_of_a_var': (GO + 'func one() -> Int { return 1 }\n' + GIVEN2 + main_of(NEW + 'put(c, cur)\nvar g: func() -> Int = one\nval z = g()\ng = func() -> Int { return go(c) }\nboth(g, peek)'), True),
    'given_out_of_a_var_new': (GO + 'func one() -> Int { return 1 }\nfunc two() -> Int { return 2 }\n' + GIVEN2 + main_of(NEW + 'put(c, cur)\nvar g: func() -> Int = one\nval z = g()\ng = two\nboth(g, peek)'), False),
    'given_a_var_beside_the_task': (GO + 'func both1(f: threadsafe func() -> Int) {\n    var g = f\n    val t = spawn("t") { return f() }\n    g = peek\n    println("{g()} {await t}")\n}\n' + GIVEN2 + main_of(NEW + 'put(c, cur)\nboth1(func() -> Int { return go(c) })'), True),
    'each_task_awaited_in_a_sum': (GO + START + main_of(STARTED + 'var s = 0\nfor t in ts { s = s + (await t) }\nprintln("{s} {peek()}")'), False),
    'each_task_awaited_in_a_condition': (GO + START + main_of(STARTED + 'for t in ts { if (await t) > 3 { println("x") } }\nprintln("{peek()}")'), False),
    'each_task_awaited_before_a_continue': (GO + START + main_of(STARTED + 'for t in ts {\n    val r = await t\n    if r == 0 { continue }\n    println("{r}")\n}\nprintln("{peek()}")'), False),
    'tasks_awaited_after_a_continue': (GO + START + main_of(STARTED + 'for i in range(ts.len()) {\n    if i == 0 { continue }\n    println("{await ts[i]}")\n}\nprintln("{peek()}")'), True),
    'tasks_awaited_after_an_and': (GO + START + main_of(STARTED + 'for i in range(ts.len()) {\n    if i > 5 and (await ts[i]) > 0 { println("x") }\n}\nprintln("{peek()}")'), True),
    'each_task_awaited_with_no_list': (GO + START + main_of(NEW + 'put(c, cur)\nval l = [c]\nfor t in l.map(start) { println("{await t}") }\nprintln("{peek()}")'), False),
    'sort_by_takes_it': (GO + main_of(NEW + 'put(c, cur)\nvar l = [c]\nval t = spawn("t") {\n    return peek()\n}\nl.sort_by(go)\nprintln("{l.len()} {await t}")'), True),
    'sort_by_takes_another': (GO + main_of(NEW + 'put(c, shared Acc(1))\nvar l = [c]\nval t = spawn("t") {\n    return peek()\n}\nl.sort_by(go)\nprintln("{l.len()} {await t}")'), False),
    'sort_by_gives_it_away': (GO + 'val OUT = shared Channel[shared Channel[shared Acc]](4)\nfunc keep(ch: shared Channel[shared Acc]) -> Int {\n    OUT.send(ch)\n    return 1\n}\n' + main_of(NEW + 'var l = [c]\nl.sort_by(keep)\nval d = OUT.recv()\nput(d, cur)\nval t = spawn("t") { return peek() }\nprintln("{go(c)} {await t}")'), True),
    'var_called_under_the_lock': (GO + START + LOCKS + '' + main_of(NEW + 'put(c, cur)\nval t = spawn("t") {\n    val k = GL.lock()\n    return peek()\n}\nvar f = func() -> Int { return go(c) }\nif true {\n    val k = GL.lock()\n    println("{f()}")\n}\nprintln("{await t}")'), False),
    'var_called_with_and_without_the_lock': (GO + START + LOCKS + '' + main_of(NEW + 'put(c, shared Acc(1))\nput(c, cur)\nval t = spawn("t") {\n    val k = GL.lock()\n    return peek()\n}\nvar f = func() -> Int { return go(c) }\nif true {\n    val k = GL.lock()\n    println("{f()}")\n}\nprintln("{f()} {await t}")'), True),
    'var_run_by_another_with_and_without_the_lock': (GO + START + LOCKS + '' + main_of(NEW + 'put(c, shared Acc(1))\nput(c, cur)\nval t = spawn("t") {\n    val k = GL.lock()\n    return peek()\n}\nvar g = func() -> Int { return go(c) }\nvar f = func() -> Int {\n    var s = 0\n    if true {\n        val k = GL.lock()\n        s = g()\n    }\n    return s + g()\n}\nprintln("{f()} {await t}")'), True),
    'var_leaves_a_task_under_the_lock': (GO + START + LOCKS + '' + main_of(NEW + 'put(c, cur)\nval t = spawn("t") {\n    val k = GL.lock()\n    return peek()\n}\nvar f = func() -> Int {\n    spawn("in") { println("{go(c)}") }\n    return 1\n}\nif true {\n    val k = GL.lock()\n    println("{f()}")\n}\nprintln("{await t}")'), True),
    'var_parameter_given_another': (GO + START + LOCKS + 'func run(var p: func() -> Int, ch: shared Channel[shared Acc]) {\n    p = func() -> Int { return go(ch) }\n    val t = spawn("t") { return peek() }\n    println("{p()} {await t}")\n}\nfunc one() -> Int { return 1 }\n' + main_of(NEW + 'put(c, cur)\nvar x: func() -> Int = one\nrun(x, c)'), True),
    'var_given_it_after_the_task': (GO + START + LOCKS + 'func one() -> Int { return 1 }\n' + main_of(NEW + 'put(c, cur)\nval t = spawn("t") { return peek() }\nvar f: func() -> Int = one\nprintln("{f()} {await t}")\nf = func() -> Int { return go(c) }\nprintln("{f()}")'), False),
    'ends_with_the_callee': (GO + f'func start({CH}) {{\n    val w = spawn("w") {{ return go(ch) }}\n}}\n' + main_of(NEW + 'put(c, cur)\nstart(c)\nprintln("{peek()}")'), False),
}


def crossed(n):
    """Lambdas in a `var` that run every other: each is read once, not once for each way to it."""
    lines = [f'var f{i}: func() -> Int = one' for i in range(n)]
    lines += [f'f{i} = func() -> Int {{ return ' + ' + '.join(f'f{k}()' for k in range(n)) + ' }' for i in range(n)]
    return (GO + 'func one() -> Int { return 1 }\n' + main_of(NEW + 'val t = spawn("t") { return peek() }\n' + '\n'.join(lines) + '\nif one() > 5 { println("{f0()}") }\nprintln("{await t}")'))

# Turns that have an order (#4029): (what is declared, the body of main after the
# channel, does it race). BOTH(a, b): turn 0 does `a` and turn 1 does `b`.
GO = f'func go({CH}) -> Int {{\n    val a: shared Acc = ch.recv()\n    return work(a)\n}}\n'
GIVE = f'func give({CH}) {{ ch.send(cur) }}\n'
USE, PEEK = 'println("{go(c)}")', 'println("{peek()}")'
FULL, FRESH, SIGNAL = 'put(c, cur)', 'put(c, shared Acc(1))', 'val d = shared Channel[Int](4)'
WAIT = 'val x = d.recv()'


def both(first, second, turns=2, last=None):
    out = [f'for k in range({turns}) parallel {{', '    if k == 0 {'] + [indent(x, 2).rstrip('\n') for x in first]
    out += ['    } elif k == 1 {' if last else '    } else {'] + [indent(x, 2).rstrip('\n') for x in second]
    if last:
        out += ['    } else {'] + [indent(x, 2).rstrip('\n') for x in last]
    return '\n'.join(out + ['    }', '}'])


ENDS = 'object Rd {\n    var n: Int\n    init(n: Int) { self.n = n }\n    drop { println("{peek()}") }\n}\nfunc mk() -> shared Rd { return shared Rd(1) }\n'
RUN = f'func run({CH}) {{\n' + indent(SIGNAL) + indent(both(['println("{peek()}")', 'd.send(1)'], [WAIT, 'println("{go(ch)}")'])) + '}\n'
RUN_ONE = f'func run({CH}) {{\n    for k in range(2) parallel {{\n        if k == 0 {{ println("{{peek()}} {{go(ch)}}") }}\n    }}\n}}\n'
ORDER = {
    # Both uses are made by one turn.
    'one_turn': ('', [FULL, 'for k in range(2) parallel {\n    if k == 0 { println("{go(c)} {peek()}") }\n}'], False),
    'one_turn_of_four': ('', [FULL, 'for k in range(4) parallel {\n    if k > 1 and k < 3 { println("{go(c)} {peek()}") }\n}'], False),
    'one_turn_by_elif': ('', [FULL, both(['println("a")'], [USE, PEEK], 4, ['println("b")'])], False),
    'two_turns_by_or': ('', [FULL, 'for k in range(3) parallel {\n    if k == 0 or k == 1 {\n        if k == 0 { println("{go(c)}") } else { println("{peek()}") }\n    }\n}'], True),
    'two_turns_of_the_rest': ('', [FULL, 'for k in range(3) parallel {\n    if k >= 1 {\n        if k == 2 { println("{go(c)}") } else { println("{peek()}") }\n    }\n}'], True),
    'two_turns_of_a_list': ('', [FULL, FULL, 'val xs = [8, 8]\nfor x in xs parallel {\n    if x == 8 { println("{go(c)} {peek()}") }\n}'], True),
    'turns_in_one_turn': ('', [FULL, 'for k in range(2) parallel {\n    if k == 0 {\n        for j in range(2) parallel {\n            if j == 0 { println("{go(c)}") } else { println("{peek()}") }\n        }\n    }\n}'], True),
    'task_in_one_turn': ('', [FULL, 'for k in range(2) parallel {\n    if k == 0 {\n        val t = spawn("t") { println("{go(c)}") }\n        println("{peek()}")\n        await t\n    }\n}'], True),
    # One turn waits for the other.
    'turn_reads_when_told': ('', [FULL, SIGNAL, both([USE, 'd.send(1)'], [WAIT, PEEK])], False),
    'turn_takes_when_told': ('', [FULL, SIGNAL, both([WAIT, USE], [PEEK, 'd.send(1)'])], False),
    'turn_told_too_early': ('', [FULL, SIGNAL, both(['d.send(1)', USE], [WAIT, PEEK])], True),
    'turn_told_before_the_loop': ('', [FULL, SIGNAL, 'd.send(1)', both([USE, 'd.send(1)'], [WAIT, PEEK])], True),
    'turn_told_by_a_second_name': ('', [FULL, SIGNAL, 'val e = d', 'e.send(1)', both([USE, 'd.send(1)'], [WAIT, PEEK])], True),
    'turn_told_by_a_third_turn': ('', [FULL, SIGNAL, both([USE, 'd.send(1)'], [WAIT, PEEK], 3, ['d.send(2)'])], True),
    'turn_told_by_a_shared_channel': ('val DD = shared Channel[Int](4)\n', [FULL, 'val mk = func() -> shared Channel[Int] { return DD }', 'val d = mk()', 'DD.send(1)', both([USE, 'd.send(1)'], [WAIT, PEEK])], True),
    'turn_told_on_each_round': ('', [FULL, FULL, SIGNAL, both(['for j in range(2) {\n    println("{go(c)}")\n    d.send(1)\n}'], [WAIT, PEEK])], True),
    'turn_told_after_a_closed_channel': ('', [FULL, SIGNAL, 'd.close()', both([USE], ['val x = d.next()', PEEK])], True),
    'turn_waits_under_a_condition': ('', [FULL, SIGNAL, both([USE, 'd.send(1)'], ['if k == 5 { val x = d.recv() }', PEEK])], True),
    'turn_told_before_a_defer': ('', [FULL, SIGNAL, both(['val a = c.recv()', 'defer work(a)', 'd.send(1)'], [WAIT, PEEK])], True),
    'turn_told_before_a_drop': (f'object Late {{\n    val a: shared Acc\n    init(a: shared Acc) {{ self.a = a }}\n    drop {{ for i in range({N}) {{ self.a.v += 1 }} }}\n}}\n', [FULL, SIGNAL, both(['val h = Late(c.recv())', 'd.send(1)'], [WAIT, PEEK])], True),
    'turn_told_before_a_lambda_runs': ('', [FULL, SIGNAL, both(['val a = c.recv()', 'val f = func() { println("{work(a)}") }', 'd.send(1)', 'f()'], [WAIT, PEEK])], True),
    # A value of the turn ends after the message was sent, and its block reads.
    **{f'turn_told_before_a_value_ends_{n}': (ENDS, [FULL, SIGNAL, both([v, 'd.send(1)'], [WAIT, USE])], True) for n, v in {
        'here': 'val h = Rd(1)', 'of_a_callee': 'val h = mk()', 'optional': 'val h: shared Rd? = shared Rd(1)',
        'in_a_tuple': 'val (p, q) = (shared Rd(1), 2)', 'in_a_lock': 'val h = shared Mutex(shared Rd(1))',
        'in_a_map': 'var m: Map[Int, shared Rd] = Map[Int, shared Rd]()\nm.put(1, shared Rd(1))'}.items()},
    'turn_gives_it_before_a_value_ends': (ENDS + GIVE, [both([USE], ['val h = Rd(1)', 'give(c)'])], True),
    # The order is one of a single run of the loop.
    'turns_of_a_callee_told': (RUN, [FULL, 'run(c)'], False),
    'turns_of_a_callee_one_turn': (RUN_ONE, [FULL, 'run(c)'], False),
    'turns_of_a_callee_two_calls': (RUN, [FULL, 'run(c)', FULL, 'run(c)'], False),
    'turns_of_a_callee_told_in_a_task_too': (RUN, [FULL, FULL, 'val t = spawn("t") { run(c) }', 'run(c)', 'await t'], True),
    'turns_of_a_callee_one_turn_in_a_task_too': (RUN_ONE, [FULL, FULL, 'val t = spawn("t") { run(c) }', 'run(c)', 'await t'], True),
    # (The task has started, and lasts longer than the start of the turns.)
    'turns_told_beside_a_task': ('', [FULL, SIGNAL, 'val e = shared Channel[Int](1)', 'val t = spawn("t") {\n    e.send(1)\n    for i in range(3000) { if peek() == 7 { println("7") } }\n}', 'val y = e.recv()', both([PEEK, 'd.send(1)'], [WAIT, USE]), 'await t'], True),
    'turns_beside_a_task': ('', [FULL, 'val e = shared Channel[Int](1)', 'val t = spawn("t") {\n    e.send(1)\n    for i in range(3000) { if peek() == 7 { println("7") } }\n}', 'val y = e.recv()', 'for k in range(4) parallel {\n    if k == 0 { println("{peek()} {go(c)}") }\n}', 'await t'], True),
    'turns_told_before_a_task': ('', [FULL, SIGNAL, both([PEEK, 'd.send(1)'], [WAIT, USE]), 'val t = spawn("t") { println("{peek()}") }', 'await t'], False),
    # The object itself is sent when the other use is over.
    'turn_gives_it_when_done': (GIVE, [both([USE], [PEEK, 'give(c)'])], False),
    'turn_gives_it_and_reads': (GIVE, [both([USE], [PEEK, 'give(c)', PEEK])], True),
    'turns_give_it_on_each_round': (GIVE, [both([USE], ['for j in range(2) {\n    println("{peek()}")\n    give(c)\n}'])], True),
    'turn_gives_it_in_a_callee_that_reads': (f'func give({CH}) {{\n    ch.send(cur)\n    println("{{peek()}}")\n}}\n', [both([USE], ['give(c)'])], True),
    # What is on the channel was made for it.
    'turns_after_it_was_taken_out': ('', [FULL, 'val b: shared Acc = c.recv()', FRESH, both([USE], [PEEK])], False),
    'turns_after_a_callee_took_it_out': ('', [FULL, 'val b = take_one(c)', FRESH, both([USE], [PEEK])], False),
    'turns_before_it_is_sent': ('', [FRESH, both([USE], [PEEK]), FULL, USE], False),
    'turns_with_it_behind_another_one': ('', [FRESH, FULL, both([USE], [PEEK])], False),
    'turns_that_reach_it_behind_another_one': ('', [FRESH, FULL, both([USE, USE], [PEEK])], True),
    'turns_after_another_one_was_taken_out': ('', [FRESH, 'val b: shared Acc = c.recv()', FULL, both([USE], [PEEK])], True),
}
MORE.update({f'order_{n}': (GO + extra + 'func main() {\n    val c = shared Channel[shared Acc](4)\n'
                            + ''.join(indent(x) for x in body) + '}\n', races)
             for n, (extra, body, races) in ORDER.items()})


def cells():
    out = {}
    for p in PLACES:
        for t in WAYS:
            for w in WHO:
                for s in SEND:
                    if p in BY_NAME and t != 'recv':
                        continue
                    if t not in FEW and (p not in EVERY or w in ('none', 'other_writes')):
                        continue
                    if t in FEW[1:] and w == 'none':
                        continue
                    # (Every turn would run the write.)
                    if WHO[w][1] and 'turn' in p:
                        continue
                    out[f'{p}.{t}.{w}.{s}'] = (program_of(p, t, w, s), s == 'same' and w != 'none')
    for name, (text, races) in MORE.items():
        out[name] = (HEAD + text, races)
    out['lambdas_that_run_one_another'] = (HEAD + crossed(12), False)
    return out


# Refused though correct. A cell that is accepted is to be taken off.
UNPROVEN = (
    # What a function value returns out of a channel is not followed (#3873).
    '*.function_returns_it.*.new', '*.function_returns_it_there.*.new',
    # Nor is what a function in a field does with the channel.
    'function_in_a_field.*write*.new',
    # Which lock a callee takes is not known to its caller.
    'turns_under_a_lock_of_a_callee',
    'turns_with_a_lock_in_both_callees', 'turns_given_a_lock_in_both', 'turns_in_a_helper_that_locks',
    # Nor is a lock that is reached through a value.
    'turns_under_a_lock_of_a_field', 'turns_under_a_lock_by_its_index', 'turns_with_a_lock_around_a_task',
    # A channel of a global may carry any object of its type.
    'turns_of_a_global_service',
    # When a `var` is given which function is not followed.
    'var_given_it_after_the_task',
    # A task counts as left where its handle ends, though that end waits for it.
    'ends_with_the_callee',
    # A lambda that has the channel is called with an object of that type.
    'param_of_a_lambda.*write*.new', 'param_of_an_outer_lambda.*write*.new',
    # One value holds the channel and an object of a global.
    'service.*write*.new',
    # A handle that a function gives to a task is refused, whatever else is done
    # (by a rule of the checked modes).
    'turns_param.*.new', 'turns_param.*.none.same', 'param_in_the_task.*.new', 'param_in_the_task.*.none.same',
    'param_in_a_callee_task.*.new', 'param_in_a_callee_task.*.none.same',
    # Nor may a task call a function that writes a global, whatever is beside it.
    'caller_takes_it_by_name.*.both_write.new', 'caller_takes_it_by_name.*.other_writes.new',
    'global_in_a_callee_task.*.both_write.new', 'global_in_a_callee_task.*.other_writes.new',
    'given.*.both_write.new', 'given.*.other_writes.new',
    'given_by_name.*.both_write.new', 'given_by_name.*.other_writes.new',
    'given_on.*.both_write.new', 'given_on.*.other_writes.new',
    'given_to_a_callee.*.both_write.new', 'given_to_a_callee.*.other_writes.new',
    'given_beside_a_param.*.both_write.new', 'given_beside_a_param.*.other_writes.new',
    'given_beside_a_callee_task.*.both_write.new', 'given_beside_a_callee_task.*.other_writes.new',
    'given_to_a_method.*.both_write.new', 'given_to_a_method.*.other_writes.new',
)


# Of the turns, those that only the checked modes refuse: a callee takes a lock,
# which is not followed, or runs a function it is given, a lock is not known by a
# name or stands around a lambda or a task, or nothing in the function shows that
# a global's object is put on the channel.
CHECKED_ONLY = (
    'turns.given_function.*', 'turns.given_lambda.*', 'turns.function_of_the_channel.*', 'turns.function_returns_it.*',
    'turns.function_returns_it_there.*', 'turns.own_lock_by_guard.*', 'turns.channel_put_in_a_lock.*',
    'turns_under_a_lock_a_lambda_is_given', 'turns_under_a_lock_of_a_callee', 'turns_of_a_global_service',
    'global_channel_turns', 'turns_of_a_channel_a_callee_fills', 'given_to_turns.*', 'turns_given_a_lock_*',
    'turns_with_a_lock_*', 'turns_beside_another_lock', 'turns_under_a_lock_of_a_field', 'turns_under_a_lock_by_its_index',
    'turns_in_a_helper_that_locks', 'turns_with_a_lock_around_a_task',
)


# Of those, the ones that are accepted: all that is on the channel was made for it (#4029).
PROVEN = ('turns.function_returns_it.*.new', 'turns.function_returns_it_there.*.new')


def refused_though_correct(name):
    return not any(fnmatch.fnmatch(name, p) for p in PROVEN) and any(fnmatch.fnmatch(name, p) for p in UNPROVEN)


def every_build(name):
    """Two turns that race are an error with the checker off too (#2216)."""
    return 'turn' in name.split('.')[0] and not any(fnmatch.fnmatch(name, p) for p in CHECKED_ONLY)


def tsan(iron, path, races):
    """`--no-borrow-check` leaves out what every build refuses too."""
    exe = path[:-5]
    env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0', TSAN_OPTIONS='exitcode=66')
    b = subprocess.run([iron, 'build', '--no-borrow-check', path, '-o', exe], capture_output=True, text=True, env=env,
                       timeout=300)
    if b.returncode:
        return 'does not build: ' + (b.stdout + b.stderr)[:600]
    said = ''
    # (Two accesses may happen to be ordered: a racing one gets more runs.)
    for _ in range(8 if races else 3):
        r = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=120)
        said += r.stdout + r.stderr
        if 'data race' in said or (r.returncode and not races):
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
                checks[0] += 1
                r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True,
                                   timeout=120)
                said = r.stdout + r.stderr
                must = races or refused_though_correct(name)
                if mode == 'off':
                    must = must and every_build(name) and (races or not name.startswith('turns_param'))
                if mode == 'off' and races and not every_build(name):
                    continue   # (borrow_turn_run.c refuses those it can follow, #4029)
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
