#!/usr/bin/env python3
"""An object of a global that is in a lock too (#3972).

Two ways to one object, neither of which names it: a global (`cur`), and a
lock that the function made around it (OWN) or a lock global that holds it
(HELD). Every program has a use through the lock on one thread and a use by
another name on the other. Where the two may be one object, one side writes
and no common lock orders them, the program must be E0379 (or E0380: a task may
not write a global); every other one
must be accepted.

Usage: global_lock_matrix.py BUILD_DIR [-j N] [--part K/N] [--modes M,..] [--keep DIR] [--tsan] [CELL...]
       CELL is a name of a cell, where any part may be `*`. --keep writes
       every program there, racing ones as bad_*.iron and the others as
       ok_*.iron. --tsan builds each with the checker off and runs it under
       ThreadSanitizer instead, which must report the racing ones and
       nothing else.
"""
import argparse
import fnmatch
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

N = 20000
HEAD = f'''object Acc {{
    var v: Int
    init(v: Int) {{ self.v = v }}
    func up() {{ self.v += 1 }}
    readonly func see() -> Int {{ return self.v }}
}}
object Msg {{
    var a: shared Acc
    init(a: shared Acc) {{ self.a = a }}
}}
object Lk {{
    val m: Mutex[shared Acc]
    init(a: shared Acc) {{ self.m = Mutex[shared Acc](a) }}
}}
func peek() -> Int {{ return cur.v }}
func hand() -> shared Acc {{ return cur }}
func fresh() -> shared Acc {{ return shared Acc(3) }}
func up(a: shared Acc) {{ a.v += 1 }}
func see(a: shared Acc) -> Int {{ return a.v }}
func in_lock(m: shared Mutex[shared Acc]) -> Int {{
    m.lock().get().v += 1
    return 1
}}
func see_in_lock(m: shared Mutex[shared Acc]) -> Int {{ return m.lock().get().v }}
func z_of(n: Int) {{ val k = n + 1 }}
func locked(a: shared Acc) -> shared Mutex[shared Acc] {{ return shared Mutex[shared Acc](a) }}
func swap_in(m: shared Mutex[shared Acc], a: shared Acc) {{ m.lock().set(a) }}
'''
CUR = 'var cur = shared Acc(1)\nfunc add(a: shared Acc) { cur = a }\n'
VAL = 'val cur = shared Acc(1)\n'

# What is done with the object `x`, and whether it writes.
USES = {
    'writes': ('x.v += 1\nreturn 1', True),
    'reads': ('return x.v', False),
    'method': ('x.up()\nreturn 1', True),
    'callee': ('up(x)\nreturn 1', True),
    'callee_reads': ('return see(x)', False),
}
# The body of `g`: a lock of its own around the object FROM, and `x` out of it.
OWN = {
    'ctor': 'val a = FROM\nval m = Mutex[shared Acc](a)\nval l = m.lock()\nval x = l.get()',
    'ctor_inferred': 'val m = Mutex(FROM)\nval l = m.lock()\nval x = l.get()',
    'guard': 'val m = Mutex[shared Acc](FROM)\nval l = m.lock()\nval x = l.get()',
    'set': 'val m = Mutex[shared Acc](shared Acc(0))\nm.lock().set(FROM)\nval l = m.lock()\nval x = l.get()',
    'set_by_guard': 'val m = Mutex[shared Acc](shared Acc(0))\nval l = m.lock()\nl.set(FROM)\nval x = l.get()',
    'rwlock_write': 'val m = RWLock[shared Acc](FROM)\nval l = m.write()\nval x = l.get()',
    'rwlock_read': 'val m = RWLock[shared Acc](FROM)\nval l = m.read()\nval x = l.get()',
    'shared_lock': 'val m = shared Mutex[shared Acc](FROM)\nval l = m.lock()\nval x = l.get()',
    'renamed': 'val m = shared Mutex[shared Acc](FROM)\nval n = m\nval l = n.lock()\nval x = l.get()',
    'made_by_callee': 'val m = locked(FROM)\nval l = m.lock()\nval x = l.get()',
    'set_by_callee': 'val m = shared Mutex[shared Acc](shared Acc(0))\nswap_in(m, FROM)\nval l = m.lock()\nval x = l.get()',
    'in_place': 'val m = Mutex[shared Acc](FROM)\nAT(m.lock().get())\nval x = shared Acc(0)',
    'used_by_callee': 'val m = shared Mutex[shared Acc](FROM)\nz_of(IN_LOCK(m))\nval x = shared Acc(0)',
    'in_a_field': 'val h = Lk(FROM)\nval l = h.m.lock()\nval x = l.get()',
    'in_a_list': 'val ms = [shared Mutex[shared Acc](FROM)]\nval l = ms[0].lock()\nval x = l.get()',
    'loop_over': 'val ms = [shared Mutex[shared Acc](FROM)]\nfor m in ms { z_of(IN_LOCK(m)) }\nval x = shared Acc(0)',
    'box': 'val m = Mutex[Msg](Msg(FROM))\nval l = m.lock()\nAT(l.get().a)\nval x = shared Acc(0)',
    'list_in_lock': 'val m = Mutex[[shared Acc]]([FROM])\nval l = m.lock()\nAT(l.get()[0])\nval x = shared Acc(0)',
    'lock_in_lock': 'val m = Mutex[shared Mutex[shared Acc]](locked(FROM))\nval k = m.lock()\nval n = k.get()\nval l = n.lock()\nval x = l.get()',
    'optional': 'val m = Mutex[shared Acc?](FROM)\nval l = m.lock()\nval x = l.get()\nif x == null { return 0 }',
}
# What `g` puts in the lock, and whether it is the global's object.
FROMS = {'global': ('cur', True), 'handed': ('hand()', True), 'own': ('shared Acc(5)', False), 'made': ('fresh()', False)}

# The two sides of a program around `g`: (is `cur` a `var`, the code, does the other side write).
# (A task may not read a global that something assigns, nor write one: E0380, whatever is beside it.)
OWN_SIDES = {
    # `o` is the object of `cur`, by its name in the task.
    'named_writes': (True, f'val o = shared Acc(1)\nadd(o)\nval t = spawn("t") {{\n    for i in range({N}) {{ o.v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += g() }}\nprintln("{{await t}} {{z}}")', True),
    'named_reads': (True, f'val o = shared Acc(1)\nadd(o)\nval t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += o.v }}\n    return s\n}}\nfor i in range({N}) {{ z += g() }}\nprintln("{{await t}} {{z}}")', False),
    'callee_reads': (False, f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += peek() }}\n    return s\n}}\nfor i in range({N}) {{ z += g() }}\nprintln("{{await t}} {{z}}")', False),
    'g_in_task': (False, f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += g() }}\n    return s\n}}\nfor i in range({N}) {{ z += peek() }}\nprintln("{{await t}} {{z}}")', False),
    'g_in_task_fires_beside': (False, f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += g() }}\n    return s\n}}\nfor i in range({N}) {{ z += fires() }}\nprintln("{{await t}} {{z}}")', True),
    'g_on_both_sides': (False, f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += g() }}\n    return s\n}}\nfor i in range({N}) {{ z += g() }}\nprintln("{{await t}} {{z}}")', False),
    'after_the_task': (True, f'val o = shared Acc(1)\nadd(o)\nval t = spawn("t") {{\n    for i in range({N}) {{ o.v += 1 }}\n    return 1\n}}\nprintln("{{await t}} {{g()}}")', None),
}

# A lock global with an object: (declarations, the text that takes the lock's object out, is it that of `cur`).
HELD = {
    'init': ('val cur = shared Acc(1)\nval GL = Mutex(cur)\n', ('GL.lock()', ''), True),
    'init_later_global': ('val base = shared Acc(1)\nvar cur = base\nval GL = Mutex(base)\n', ('GL.lock()', ''), True),
    'rwlock': ('val cur = shared Acc(1)\nval GL = RWLock(cur)\n', ('GL.write()', ''), True),
    'shared_lock': ('val cur = shared Acc(1)\nval GL = shared Mutex(cur)\n', ('GL.lock()', ''), True),
    'box': ('val cur = shared Acc(1)\nval GL = Mutex(Msg(cur))\n', ('GL.lock()', '.a'), True),
    'field_of_global': ('val cur = shared Acc(1)\nval GL = Lk(cur)\n', ('GL.m.lock()', ''), True),
    'list_in_lock': ('val cur = shared Acc(1)\nval GL = Mutex([cur])\n', ('GL.lock()', '[0]'), True),
    'made_by_callee': (VAL + 'val GL = locked(cur)\n', ('GL.lock()', ''), True),
    'handed_to_init': (VAL + 'val GL = Mutex(hand())\n', ('GL.lock()', ''), True),
    'stored_by_main': (VAL + 'val GL = Mutex(shared Acc(0))\n', ('GL.lock()', ''), True),
    'stored_by_callee': (VAL + 'val GL = Mutex(shared Acc(0))\nfunc fill_gl() { GL.lock().set(cur) }\n', ('GL.lock()', ''), True),
    'filled_with_one': (CUR + 'val GL = Mutex(shared Acc(0))\nfunc lend() {\n    val a = shared Acc(9)\n    GL.lock().set(a)\n    cur = a\n}\n', ('GL.lock()', ''), True),
    'two_from_one': ('val base = shared Acc(1)\nvar cur = base\nval GL = Mutex(base)\n', ('GL.lock()', ''), True),
    'own_objects': ('val cur = shared Acc(1)\nval GL = Mutex(shared Acc(2))\n', ('GL.lock()', ''), False),
    'own_object_var': (CUR + 'val GL = Mutex(shared Acc(2))\n', ('GL.lock()', ''), False),
    'own_objects_rwlock': ('val cur = shared Acc(1)\nval GL = RWLock(shared Acc(2))\n', ('GL.write()', ''), False),
    'own_objects_shared': ('val cur = shared Acc(1)\nval GL = shared Mutex(shared Acc(2))\n', ('GL.lock()', ''), False),
    'own_objects_one_val': ('val (cur, GL) = (shared Acc(1), Mutex(shared Acc(2)))\n', ('GL.lock()', ''), False),
}
# Run by `main` before the task starts.
BEFORE = {'stored_by_main': 'GL.lock().set(cur)\n', 'stored_by_callee': 'fill_gl()\n', 'filled_with_one': 'lend()\n'}
HELD_SIDES = {
    'lock_in_task': f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += g() }}\n    return s\n}}\nfor i in range({N}) {{ z += OTHER }}\nprintln("{{await t}} {{z}}")',
    'lock_beside': f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += OTHER }}\n    return s\n}}\nfor i in range({N}) {{ z += g() }}\nprintln("{{await t}} {{z}}")',
}
# The use by another name: (text, does it write).
OTHERS = {'peek': ('peek()', False), 'fires': ('fires()', True), 'named': ('cur.v', False)}


FIRES = 'func fires() -> Int {\n    cur.v += 1\n    return 1\n}\n'


def indent(text, by='    '):
    return ''.join(by + l + '\n' if l else '\n' for l in text.split('\n'))


def main_of(text):
    return 'func main() {\n' + indent('var z = 0\n' + text) + '}\n'


def used(body, use):
    """`AT(e)`: the use of an object that may have no name (it would outlive the guard)."""
    writes = USES[use][1]
    body = re.sub(r'AT\((.*)\)', r'\1.up()' if writes else r'z_of(\1.v)', body)
    return body.replace('IN_LOCK', 'in_lock' if writes else 'see_in_lock') + '\n' + USES[use][0]


def own_program(way, use, source, side):
    body = used(OWN[way].replace('FROM', FROMS[source][0]), use)
    var, text, _ = OWN_SIDES[side]
    return (CUR if var else VAL) + HEAD + 'func g() -> Int {\n' + indent(body) + '}\n' + (FIRES if 'fires()' in text else '') + main_of(text)


def own_races(use, source, side):
    writes, other = USES[use][1], OWN_SIDES[side][2]
    if not FROMS[source][1] or other is None:
        return False
    return writes or bool(other)


def held_program(way, use, other, side):
    decls, take, _ = HELD[way]
    body = used(f'val l = {take[0]}\n' + (f'AT(l.get(){take[1]})\nval x = shared Acc(0)' if take[1] else 'val x = l.get()'), use)
    return (decls + HEAD + (FIRES if other == 'fires' else '') + 'func g() -> Int {\n' + indent(body) + '}\n' +
            main_of(BEFORE.get(way, '') + HELD_SIDES[side].replace('OTHER', OTHERS[other][0])))


FEW_USES = ('writes', 'reads')
FULL_OWN, FULL_HELD = ('ctor', 'set'), ('init', 'own_objects')


def more():
    out = {}
    task = lambda a, b: main_of(f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += {a} }}\n    return s\n}}\nfor i in range({N}) {{ z += {b} }}\nprintln("{{await t}} {{z}}")')
    wr = lambda name, lock: f'func {name}() -> Int {{\n    {lock}.lock().get().v += 1\n    return 1\n}}\n'
    out['one_lock_on_both_sides'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + wr('h', 'GL') + task('g()', 'h()'), False)
    out['two_lock_globals_of_one_object'] = (VAL + 'val GL = Mutex(cur)\nval GM = Mutex(cur)\n' + HEAD + wr('g', 'GL') + wr('h', 'GM') + task('g()', 'h()'), True)
    out['two_lock_globals_of_two_objects'] = ('val GL = Mutex(shared Acc(1))\nval GM = Mutex(shared Acc(2))\n' + CUR + HEAD + wr('g', 'GL') + wr('h', 'GM') + task('g()', 'h()'), False)
    out['lock_global_beside_an_own_lock'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + 'func h() -> Int {\n    val m = Mutex(cur)\n    m.lock().get().v += 1\n    return 1\n}\n' + task('g()', 'h()'), True)
    out['deeper'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g0', 'GL') + 'func g() -> Int { return g0() }\nfunc h() -> Int { return peek() }\n' + task('g()', 'h()'), True)
    out['lambda_in_task'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + main_of(f'val f = func() -> Int {{ return g() }}\nval t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += f() }}\n    return s\n}}\nfor i in range({N}) {{ z += peek() }}\nprintln("{{await t}} {{z}}")'), True)
    out['function_value_beside'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + main_of(f'val f = g\nval t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += peek() }}\n    return s\n}}\nfor i in range({N}) {{ z += f() }}\nprintln("{{await t}} {{z}}")'), True)
    out['only_the_lock_is_replaced'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + 'func g() -> Int {\n    GL.lock().set(shared Acc(4))\n    return 1\n}\n' + FIRES + task('g()', 'fires()'), False)
    out['number_in_the_lock'] = (VAL + 'val GL = Mutex(0)\n' + HEAD + 'func g() -> Int {\n    val l = GL.lock()\n    l.set(l.get() + 1)\n    return 1\n}\n' + FIRES + task('g()', 'fires()'), False)
    out['lock_of_a_copy'] = (VAL + 'func rd() -> Int {\n    val own = Mutex(cur.v)\n    return own.lock().get()\n}\n' + HEAD + task('rd()', 'peek()'), False)
    out['parameter_in_the_lock'] = (CUR + HEAD + 'func g(a: shared Acc) -> Int {\n    val m = Mutex[shared Acc](a)\n    m.lock().get().v += 1\n    return 1\n}\n' + main_of(f'val k = shared Acc(1)\nadd(k)\nval t = spawn("t") {{\n    for i in range({N}) {{ k.v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += g(cur) }}\nprintln("{{await t}} {{z}}")'), True)
    out['own_object_beside_the_global'] = (CUR + HEAD + 'func g(a: shared Acc) -> Int {\n    val m = Mutex[shared Acc](a)\n    m.lock().get().v += 1\n    return 1\n}\n' + main_of(f'val mine = shared Acc(7)\nval k = shared Acc(1)\nadd(k)\nval t = spawn("t") {{\n    for i in range({N}) {{ k.v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += g(mine) }}\nprintln("{{await t}} {{z}}")'), False)
    # Two threads under one lock that the code of `g` gives to its own task.
    out['one_own_lock_for_a_task'] = (CUR + HEAD + 'func g() -> Int {\n    val m = shared Mutex[shared Acc](cur)\n    val t = spawn("in") { return in_lock(m) }\n    val n = in_lock(m)\n    return await t + n\n}\n' + main_of('println("{g()} {z}")'), False)
    out['one_own_lock_named_in_both'] = (CUR + HEAD + main_of(f'val m = shared Mutex[shared Acc](cur)\nval t = spawn("in") {{\n    for i in range({N}) {{ m.lock().get().v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ m.lock().get().v += 1 }}\nprintln("{{await t}} {{z}}")'), False)
    out['own_lock_in_task_peek_beside'] = (CUR + HEAD + main_of(f'val m = shared Mutex[shared Acc](cur)\nval t = spawn("in") {{\n    for i in range({N}) {{ m.lock().get().v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += peek() }}\nprintln("{{await t}} {{z}}")'), True)
    out['own_lock_by_callee_in_task_peek_beside'] = (CUR + HEAD + main_of(f'val m = shared Mutex[shared Acc](cur)\nval t = spawn("in") {{\n    for i in range({N}) {{ in_lock(m) }}\n    return 1\n}}\nfor i in range({N}) {{ z += peek() }}\nprintln("{{await t}} {{z}}")'), True)
    for how, use in (('in_place', 'm.lock().get().v += 1'), ('by_callee', 'val n = in_lock(m)')):
        mine = 'val m = shared Mutex[shared Acc](SRC)\n'
        turn = f'for i in range({N}) parallel {{\n    {use}\n    val k = peek()\n}}\nprintln("{{z}}")'
        beside = f'val t = spawn("in") {{\n    var s = 0\n    for i in range({N}) {{ s += peek() }}\n    return s\n}}\nfor i in range({N}) {{ {use} }}\nprintln("{{await t}} {{z}}")'
        left = f'func start(m: shared Mutex[shared Acc]) {{\n    val _ = spawn("l") {{\n        for i in range({10 * N}) {{ {use} }}\n        return 1\n    }}\n}}\n'
        for source, races in (('cur', True), ('shared Acc(8)', False)):
            kind = 'global' if races else 'own'
            for var, decls in (('', VAL), ('_var', CUR)):
                if var and not races:
                    continue
                out[f'lock_here_{how}_in_turns{var}_{kind}'] = (decls + HEAD + main_of(mine.replace('SRC', source) + turn), races)
                out[f'lock_here_{how}_beside{var}_{kind}'] = (decls + HEAD + main_of(mine.replace('SRC', source) + (beside if not var else beside.replace('peek()', 'cur.v'))), races)
                out[f'lock_given_{how}_to_a_left_task{var}_{kind}'] = (decls + HEAD + left + main_of(mine.replace('SRC', source) + f'start(m)\nfor i in range({10 * N}) {{ z += peek() }}\nprintln("{{z}}")'), races)
    # A task that a callee left running, and a write by another name, with no lock at all.
    left = f'func start() {{\n    val _ = spawn("l") {{\n        var s = 0\n        for i in range({10 * N}) {{ s += peek() }}\n        return s\n    }}\n}}\n'
    for how, body in (('by_callee', 'up(SRC)'), ('renamed', 'val o = SRC\no.v += 1'), ('handed', 'val o = GET\no.v += 1')):
        for races in (True, False):
            text = body.replace('SRC', 'cur' if races else 'shared Acc(8)').replace('GET', 'hand()' if races else 'fresh()')
            out[f'left_reader_{how}_{"global" if races else "own"}'] = (
                VAL + HEAD + 'func g() {\n' + indent(text) + '}\n' + left + main_of(f'start()\nfor i in range({10 * N}) {{ g() }}\nprintln("{{z}}")'), races)
            # (The end of the handle waits for the task.)
            out[f'ended_reader_{how}_{"global" if races else "own"}'] = (
                VAL + HEAD + 'func g() {\n' + indent(text) + '}\n' + left.replace('val _', 'val h') + main_of(f'start()\nfor i in range({N}) {{ g() }}\nprintln("{{z}}")'), False)
    # Turns of a parallel loop.
    out['turns_own_lock'] = (CUR + HEAD + 'func g() {\n    val m = Mutex[shared Acc](cur)\n    m.lock().get().v += 1\n}\n' + main_of(f'for i in range({N}) parallel {{ g() }}\nprintln("{{cur.v}} {{z}}")'), True)
    out['turns_lock_global'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + main_of(f'for i in range({N}) parallel {{ val n = g() }}\nprintln("{{cur.v}} {{z}}")'), False)
    out['turns_lock_global_and_peek'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + main_of(f'for i in range({N}) parallel {{\n    val n = g()\n    val k = peek()\n}}\nprintln("{{cur.v}} {{z}}")'), True)
    return out


# How else the use through the lock is reached: (declarations, what is run in
# main first, the use). FROM is the object that is put in the lock and HIT(e)
# the use of the object `e`.
SHAPES = {
    'global': ('val GL = Mutex(FROM)\nfunc g() { HIT(GL.lock().get()) }\n', '', 'g()'),
    'global_made_by_init': ('object Slot {\n    val m: shared Mutex[shared Acc]\n    val n: Int\n    init() {\n        self.n = 1\n        self.m = shared Mutex(FROM)\n    }\n}\nval SL = shared Slot()\nfunc g() { HIT(SL.m.lock().get()) }\n', '', 'g()'),
    'global_made_by_init_method': ('object Slot {\n    val m: shared Mutex[shared Acc]\n    val n: Int\n    init() {\n        self.n = 1\n        self.m = shared Mutex(FROM)\n    }\n}\nval SL = shared Slot()\npatch object Slot {\n    readonly func go() { HIT(self.m.lock().get()) }\n}\nfunc g() { SL.go() }\n', '', 'g()'),
    'global_in_place': ('val GL = Mutex(FROM)\n', '', 'HIT(GL.lock().get())'),
    'global_var': ('var GL = shared Mutex(FROM)\nfunc g() { HIT(GL.lock().get()) }\n', '', 'g()'),
    'global_list': ('val LS = [shared Mutex(FROM)]\nfunc g() { HIT(LS[0].lock().get()) }\n', '', 'g()'),
    'global_given': ('val GL = shared Mutex(FROM)\nfunc use(m: shared Mutex[shared Acc]) { HIT(m.lock().get()) }\n', '', 'use(GL)'),
    'global_given_by_callee': ('val GL = shared Mutex(FROM)\nfunc use(m: shared Mutex[shared Acc]) { HIT(m.lock().get()) }\nfunc g() { use(GL) }\n', '', 'g()'),
    'global_renamed': ('val GL = shared Mutex(FROM)\nfunc g() {\n    val m = GL\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'global_drop_block': ('val GL = Mutex(FROM)\nobject D {\n    val n: Int\n    drop { HIT(GL.lock().get()) }\n}\nfunc g() { val d = D(1) }\n', '', 'g()'),
    'global_function_given': ('val GL = Mutex(FROM)\nfunc g() { HIT(GL.lock().get()) }\nfunc ap(f: func() -> Void) { f() }\n', '', 'ap(g)'),
    'global_method': ('val GL = Mutex(FROM)\nobject W {\n    val n: Int\n    readonly func go() { HIT(GL.lock().get()) }\n}\n', '', 'W(1).go()'),
    'global_interface': ('val GL = Mutex(FROM)\ninterface Job { readonly func go() }\nobject J impl Job {\n    val n: Int\n    readonly func go() { HIT(GL.lock().get()) }\n}\nfunc drive(j: Job) { j.go() }\n', '', 'drive(J(1))'),
    'global_set_in_main': ('val GL = shared Mutex(shared Acc(2))\nfunc g() { HIT(GL.lock().get()) }\n', 'val m = GL\nm.lock().set(FROM)', 'g()'),
    'global_set_by_callee': ('val GL = shared Mutex(shared Acc(2))\nfunc g() { HIT(GL.lock().get()) }\nfunc put_in(m: shared Mutex[shared Acc], a: shared Acc) { m.lock().set(a) }\n', 'put_in(GL, FROM)', 'g()'),
    'own_by_getter': ('func mk() -> shared Mutex[shared Acc] { return shared Mutex[shared Acc](FROM) }\nfunc g() {\n    val m = mk()\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_by_getter_of_getter': ('func mk() -> shared Mutex[shared Acc] { return shared Mutex[shared Acc](FROM) }\nfunc mk2() -> shared Mutex[shared Acc] { return mk() }\nfunc g() {\n    val m = mk2()\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_set_by_callee': ('func put_in(m: shared Mutex[shared Acc]) { m.lock().set(FROM) }\nfunc g() {\n    val m = shared Mutex[shared Acc](shared Acc(0))\n    put_in(m)\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_of_a_parameter': ('func inner(a: shared Acc) {\n    val m = Mutex[shared Acc](a)\n    HIT(m.lock().get())\n}\nfunc g() { inner(FROM) }\n', '', 'g()'),
    'own_captured': ('func g() {\n    val m = shared Mutex[shared Acc](FROM)\n    val f = func() { HIT(m.lock().get()) }\n    f()\n}\n', '', 'g()'),
    'own_channel_of_locks': ('func g() {\n    val c = Channel[shared Mutex[shared Acc]](1)\n    c.send(shared Mutex[shared Acc](FROM))\n    val m = c.recv()\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_map_of_locks': ('func g() {\n    var ms = Map[Int, shared Mutex[shared Acc]]()\n    ms.put(1, shared Mutex[shared Acc](FROM))\n    val m = ms.get(1)\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_in_an_enum': ('enum E {\n    A(shared Mutex[shared Acc]),\n    B\n}\nfunc g() {\n    val e = E.A(shared Mutex[shared Acc](FROM))\n    match e {\n        E.A(m) -> { HIT(m.lock().get()) }\n        E.B -> { }\n    }\n}\n', '', 'g()'),
    'own_drop_block': ('object D {\n    val m: shared Mutex[shared Acc]\n    drop { HIT(self.m.lock().get()) }\n}\nfunc g() { val d = D(shared Mutex[shared Acc](FROM)) }\n', '', 'g()'),
    'own_interface': ('interface P { readonly func go() }\nobject PI impl P {\n    val m: shared Mutex[shared Acc]\n    readonly func go() { HIT(self.m.lock().get()) }\n}\nfunc g() {\n    val p: P = PI(shared Mutex[shared Acc](FROM))\n    p.go()\n}\n', '', 'g()'),
    'own_field_method': ('object S {\n    val m: Mutex[shared Acc]\n    init(a: shared Acc) { self.m = Mutex[shared Acc](a) }\n    readonly func go() { HIT(self.m.lock().get()) }\n}\nfunc g() {\n    val s = S(FROM)\n    s.go()\n}\n', '', 'g()'),
    'own_lambda_given': ('func with(m: shared Mutex[shared Acc], f: func(shared Acc) -> Void) {\n    val l = m.lock()\n    f(l.get())\n}\nfunc g() {\n    val m = shared Mutex[shared Acc](FROM)\n    with(m, func(a: shared Acc) { HIT(a) })\n}\n', '', 'g()'),
    'own_function_given': ('func bump(a: shared Acc) { HIT(a) }\nfunc with(m: shared Mutex[shared Acc], f: func(shared Acc) -> Void) {\n    val l = m.lock()\n    f(l.get())\n}\nfunc g() {\n    val m = shared Mutex[shared Acc](FROM)\n    with(m, bump)\n}\n', '', 'g()'),
    'own_wrapped_by_function_given': ('func wrap(a: shared Acc) -> shared Mutex[shared Acc] { return shared Mutex[shared Acc](a) }\nfunc ap(f: func(shared Acc) -> shared Mutex[shared Acc], a: shared Acc) -> shared Mutex[shared Acc] { return f(a) }\nfunc g() {\n    val m = ap(wrap, FROM)\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_wrapped_by_lambda_given': ('func ap(f: func(shared Acc) -> shared Mutex[shared Acc], a: shared Acc) -> shared Mutex[shared Acc] { return f(a) }\nfunc g() {\n    val m = ap(func(a: shared Acc) -> shared Mutex[shared Acc] { return shared Mutex[shared Acc](a) }, FROM)\n    HIT(m.lock().get())\n}\n', '', 'g()'),
    'own_wrapped_by_map': ('func wrap(a: shared Acc) -> shared Mutex[shared Acc] { return shared Mutex[shared Acc](a) }\nfunc g() {\n    val xs = [FROM]\n    val ms = xs.map(wrap)\n    HIT(ms[0].lock().get())\n}\n', '', 'g()'),
    'own_in_place': ('', '', 'HIT(Mutex[shared Acc](FROM).lock().get())'),
    'own_replaced_before': ('func g() {\n    val m = shared Mutex[shared Acc](FROM)\n    m.lock().set(shared Acc(3))\n    val k = shared Mutex[shared Acc](FROM)\n    HIT(k.lock().get())\n}\n', '', 'g()'),
}
# Ways in which the object that a lock global was made with gets another name.
# Run before the two sides, which are `g()` and `peek()`. (code, is it the object of `cur` then)
LEAKS = {
    'kept_by_a_callee': ('func keep(a: shared Acc) { cur = a }\nfunc lk() {\n    val l = GL.lock()\n    keep(l.get())\n}\n', True),
    'kept_in_a_box': ('func lk() {\n    val l = GL.lock()\n    val b = Msg(l.get())\n    cur = b.a\n}\n', True),
    'put_and_kept': ('func lk() {\n    val a = shared Acc(3)\n    GL.lock().set(a)\n    cur = a\n}\n', True),
    'given_to_a_lambda': ('func with(f: func(shared Acc) -> Void) {\n    val l = GL.lock()\n    f(l.get())\n}\nfunc lk() { with(func(a: shared Acc) { cur = a }) }\n', True),
    'handed_back': ('func pass(a: shared Acc) -> shared Acc { return a }\nfunc lk() {\n    val l = GL.lock()\n    cur = pass(l.get())\n}\n', True),
    'pushed': ('func lk() {\n    var xs: [shared Acc] = []\n    val l = GL.lock()\n    xs.push(l.get())\n    cur = xs[0]\n}\n', True),
    'sent': ('func lk() {\n    val c = Channel[shared Acc](1)\n    val l = GL.lock()\n    c.send(l.get())\n    cur = c.recv()\n}\n', True),
    'only_used': ('func lk() {\n    val l = GL.lock()\n    val q = l.get()\n    q.up()\n    l.set(shared Acc(5))\n    z_of(see(q))\n}\n', False),
    'only_another': ('func lk() { cur = shared Acc(6) }\n', False),
}
# The same for a lock that `init` puts in a field: (more of the object `Slot`, what
# `init` makes the lock around, code run before the two sides, does it leak).
FIELD_LEAKS = {
    'kept_by_a_callee': ('', 'shared Acc(2)', 'func keep(a: shared Acc) { cur = a }\nfunc lk() {\n    val l = SL.m.lock()\n    keep(l.get())\n}\n', True),
    'put_and_kept': ('', 'shared Acc(2)', 'func lk() {\n    val a = shared Acc(3)\n    SL.m.lock().set(a)\n    cur = a\n}\n', True),
    'put_by_another_name': ('', 'shared Acc(2)', 'func lk() {\n    val o = SL\n    val m = o.m\n    m.lock().set(cur)\n}\n', True),
    'field_given': ('', 'shared Acc(2)', 'func fil(m: shared Mutex[shared Acc]) { m.lock().set(cur) }\nfunc lk() { fil(SL.m) }\n', True),
    'field_handed_back': ('    readonly func lock_of() -> shared Mutex[shared Acc] { return self.m }\n', 'shared Acc(2)', 'func lk() { SL.lock_of().lock().set(cur) }\n', True),
    'object_handed_back': ('    readonly func give() -> shared Acc {\n        val l = self.m.lock()\n        return l.get()\n    }\n', 'shared Acc(2)', 'func lk() { cur = SL.give() }\n', True),
    'init_from_a_global': ('', 'cur', 'func lk() { }\n', True),
    'init_from_a_callee': ('', 'hand()', 'func lk() { }\n', True),
    'field_in_a_list': ('', 'shared Acc(2)', 'func lk() {\n    val ms = [SL.m]\n    ms[0].lock().set(cur)\n}\n', True),
    'field_in_a_lambda': ('', 'shared Acc(2)', 'func lk() {\n    val o = SL\n    val f = func() { o.m.lock().set(cur) }\n    f()\n}\n', True),
    'through_an_interface': ('', 'shared Acc(2)', 'interface Filled { readonly func fil(a: shared Acc) }\npatch object Slot impl Filled {\n    readonly func fil(a: shared Acc) { self.m.lock().set(a) }\n}\nfunc lk() {\n    val f: Filled = Slot()\n    f.fil(cur)\n    SL.fil(cur)\n}\n', True),
    'only_used': ('    readonly func bump() { self.m.lock().get().v += 1 }\n', 'shared Acc(2)', 'func lk() {\n    SL.bump()\n    SL.m.lock().set(shared Acc(5))\n    val l = SL.m.lock()\n    z_of(see(l.get()))\n}\n', False),
    'only_another_slot': ('', 'shared Acc(2)', 'func lk() {\n    val o = shared Slot()\n    o.m.lock().get().v += 1\n    cur = shared Acc(7)\n}\n', False),
}
# Where the two uses stand. A is the one through the lock, B the other.
STANDS = {
    'in_task': ('', f'val t = spawn("t") {{\n    for i in range({N}) {{ A }}\n    return 1\n}}\nfor i in range({N}) {{ z += B }}\nprintln("{{await t}} {{z}}")'),
    'beside': ('', f'val t = spawn("t") {{\n    var s = 0\n    for i in range({N}) {{ s += B }}\n    return s\n}}\nfor i in range({N}) {{ A }}\nprintln("{{await t}} {{z}}")'),
    'two_tasks': ('', f'val t = spawn("t") {{\n    for i in range({N}) {{ A }}\n    return 1\n}}\nval u = spawn("u") {{\n    var s = 0\n    for i in range({N}) {{ s += B }}\n    return s\n}}\nprintln("{{await t}} {{await u}} {{z}}")'),
    'turns': ('', f'for i in range({N}) parallel {{\n    A\n    val k = B\n}}\nprintln("{{z}}")'),
    'ends': (f'func start() {{\n    val h = spawn("l") {{\n        for i in range({N}) {{ A }}\n        return 1\n    }}\n}}\n', f'start()\nfor i in range({N}) {{ z += B }}\nprintln("{{z}}")'),
    'left': (f'func start() {{\n    val _ = spawn("l") {{\n        for i in range({10 * N}) {{ A }}\n        return 1\n    }}\n}}\n', f'start()\nfor i in range({10 * N}) {{ z += B }}\nprintln("{{z}}")'),
    'left_other': (f'func start() {{\n    val _ = spawn("l") {{\n        var s = 0\n        for i in range({10 * N}) {{ s += B }}\n        return s\n    }}\n}}\n', f'start()\nfor i in range({10 * N}) {{ A }}\nprintln("{{z}}")'),
    'ends_var': (f'func start() {{\n    var h = spawn("l") {{\n        for i in range({N}) {{ A }}\n        return 1\n    }}\n}}\n', f'start()\nfor i in range({N}) {{ z += B }}\nprintln("{{z}}")'),
    # (The outer task is over with the call; the one it starts is not.)
    'left_by_a_task': (f'func start() {{\n    val h = spawn("o") {{\n        val _ = spawn("l") {{\n            for i in range({10 * N}) {{ A }}\n            return 1\n        }}\n        return 1\n    }}\n}}\n', f'start()\nfor i in range({10 * N}) {{ z += B }}\nprintln("{{z}}")'),
    'left_by_an_awaited_task': (f'func start() {{\n    val h = spawn("o") {{\n        val _ = spawn("l") {{\n            for i in range({10 * N}) {{ A }}\n            return 1\n        }}\n        return 1\n    }}\n    val n = await h\n}}\n', f'start()\nfor i in range({10 * N}) {{ z += B }}\nprintln("{{z}}")'),
    'left_by_a_callee_of_a_task': (f'func deep() {{\n    val _ = spawn("l") {{\n        for i in range({10 * N}) {{ A }}\n        return 1\n    }}\n}}\nfunc start() {{\n    val h = spawn("o") {{\n        deep()\n        return 1\n    }}\n}}\n', f'start()\nfor i in range({10 * N}) {{ z += B }}\nprintln("{{z}}")'),
    'given_back': (f'func start() -> Task[Int] {{\n    val h = spawn("l") {{\n        for i in range({N}) {{ A }}\n        return 1\n    }}\n    return h.take()\n}}\n', f'val t = start()\nfor i in range({N}) {{ z += B }}\nprintln("{{await t}} {{z}}")'),
    'after_it': ('', f'val t = spawn("t") {{\n    for i in range({N}) {{ A }}\n    return 1\n}}\nval n = await t\nfor i in range({N}) {{ z += B }}\nprintln("{{n}} {{z}}")'),
}


def hit(text, writes):
    return re.sub(r'HIT\((.*?)\)( \}|\n|$)', lambda m: (m[1] + '.v += 1' if writes else f'z_of({m[1]}.v)') + m[2], text)


def shape_program(shape, writes, same, stand):
    decls, before, use = (hit(x, writes).replace('FROM', 'cur' if same else 'shared Acc(8)') for x in SHAPES[shape])
    starts, body = (x.replace('A ', use + ' ').replace('A\n', use + '\n').replace('B ', 'peek() ').replace('B\n', 'peek()\n')
                    for x in STANDS[stand])
    return VAL + HEAD + decls + starts + main_of((before + '\n' if before else '') + body)


def field_leak_program(leak, stand):
    more_of_it, content, code, _ = FIELD_LEAKS[leak]
    starts, body = (x.replace('A ', 'g() ').replace('B ', 'peek() ') for x in STANDS[stand])
    return (CUR + HEAD + 'object Slot {\n    val m: shared Mutex[shared Acc]\n    init() { self.m = shared Mutex(' + content + ') }\n' + more_of_it +
            '}\nval SL = shared Slot()\nfunc g() { SL.m.lock().get().v += 1 }\n' + code + starts + main_of('lk()\n' + body))


def leak_program(leak, stand):
    starts, body = (x.replace('A ', 'g() ').replace('B ', 'peek() ') for x in STANDS[stand])
    return (CUR + 'val GL = shared Mutex(shared Acc(2))\n' + HEAD + 'func g() { GL.lock().get().v += 1 }\n' + LEAKS[leak][0] +
            starts + main_of('lk()\n' + body))


def cells():
    out = {}
    for way in OWN:
        for use in USES:
            for source in FROMS:
                for side in OWN_SIDES:
                    if way == 'rwlock_read' and USES[use][1]:
                        continue   # (not under a read lock)
                    if way not in FULL_OWN and (use not in FEW_USES or source not in ('global', 'own') or
                                                side in ('after_the_task', 'named_reads')):
                        continue
                    out[f'own.{way}.{use}.{source}.{side}'] = (own_program(way, use, source, side), own_races(use, source, side))
    for way in HELD:
        for use in USES:
            for other in OTHERS:
                for side in HELD_SIDES:
                    if way not in FULL_HELD and use not in FEW_USES:
                        continue
                    # (See OWN_SIDES.)
                    if side == 'lock_beside' and (other == 'fires' or 'var cur' in HELD[way][0]):
                        continue
                    out[f'held.{way}.{use}.{other}.{side}'] = (held_program(way, use, other, side),
                                                               HELD[way][2] and (USES[use][1] or OTHERS[other][1]))
    for shape in SHAPES:
        for uses in ('writes', 'reads'):
            for source in ('global', 'own'):
                for stand in STANDS:
                    races = (uses, source) == ('writes', 'global') and stand not in ('after_it', 'ends', 'ends_var')
                    out[f'shape.{shape}.{uses}.{source}.{stand}'] = (shape_program(shape, uses == 'writes', source == 'global', stand), races)
    for leak in LEAKS:
        for stand in ('in_task', 'left'):
            out[f'leak.{leak}.{stand}'] = (leak_program(leak, stand), LEAKS[leak][1])
    for leak in FIELD_LEAKS:
        for stand in ('in_task', 'left'):
            out[f'leak.field.{leak}.{stand}'] = (field_leak_program(leak, stand), FIELD_LEAKS[leak][3])
    for name, cell in more().items():
        out[f'more.{name}'] = cell
    return out


# Refused though correct, each line with its reason. A cell that is accepted
# is to be taken off.
OVER = (
    # A lock global beside an object of its type that the code reaches by a name is
    # refused by the type (#1318), whatever is in the lock and also when both read.
    'held.*.reads.named.*', 'held.*.callee_reads.named.*', 'held.own_object*.named.*',
    # The same between two locks, whose objects no name tells apart.
    'more.two_lock_globals_of_two_objects',
    # What a list of locks has, and what a callee puts in a lock global, is not
    # followed to the place that made it (lock_keeps).
    'shape.global_list.writes.own.[!ae]*', 'shape.global_set_by_callee.writes.own.[!ae]*',
    # Turns that use a lock behind a `var` global or in a list are compared by the type.
    'shape.global_list.reads.*.turns', 'shape.global_var.*.turns',
    # A lock that is made in place is a value the call is given: what it does is not
    # told from a write, and `l.get()` as an argument is a handle that may be kept.
    'shape.own_in_place.reads.global.beside', 'shape.own_in_place.reads.global.left_other', 'shape.own_in_place.writes.own.turns',
    'shape.own_lambda_given.*', 'shape.own_function_given.*',
    # A task may not write a global without a lock that everybody takes, also when
    # nothing is beside it (E0380).
    'shape.own_[!i]*.writes.global.after_it', 'shape.own_interface.writes.global.after_it',
    'shape.own_in_an_enum.writes.global.after_it',
    'shape.own_[!i]*.writes.global.ends*', 'shape.own_interface.writes.global.ends*', 'shape.own_in_an_enum.writes.global.ends*',
)


def refused_though_correct(name):
    return any(fnmatch.fnmatch(name, p) for p in OVER)


def tsan(ironc, path, races):
    exe = path[:-5]
    env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0', TSAN_OPTIONS='exitcode=66')
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True, env=env,
                       timeout=300)
    if b.returncode:
        return 'does not build: ' + (b.stdout + b.stderr)[:600]
    said = ''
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
    ap.add_argument('--modes', default='on,strict')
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
                ok = r.returncode and set(re.findall(r'error\[(\w+)\]', said)) <= {'E0379', 'E0380'} if must else r.returncode == 0
                if not ok:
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
