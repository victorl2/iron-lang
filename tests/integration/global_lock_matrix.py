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
func z_of(n: Int) {{ if n < 0 {{ println("no") }} }}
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
    out['number_in_the_lock'] = (VAL + 'val GL = Mutex(0)\n' + HEAD + 'func g() -> Int {\n    val l = GL.lock()\n    l.set(l.get() + 1)\n    return 1\n}\nfunc fires() -> Int {\n    cur.v += 1\n    return 1\n}\n' + FIRES + task('g()', 'fires()'), False)
    out['lock_of_a_copy'] = (VAL + 'func rd() -> Int {\n    val own = Mutex(cur.v)\n    return own.lock().get()\n}\n' + HEAD + task('rd()', 'peek()'), False)
    out['parameter_in_the_lock'] = (CUR + HEAD + 'func g(a: shared Acc) -> Int {\n    val m = Mutex[shared Acc](a)\n    m.lock().get().v += 1\n    return 1\n}\n' + main_of(f'val k = shared Acc(1)\nadd(k)\nval t = spawn("t") {{\n    for i in range({N}) {{ k.v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += g(cur) }}\nprintln("{{await t}} {{z}}")'), True)
    out['own_object_beside_the_global'] = (CUR + HEAD + 'func g(a: shared Acc) -> Int {\n    val m = Mutex[shared Acc](a)\n    m.lock().get().v += 1\n    return 1\n}\n' + main_of(f'val mine = shared Acc(7)\nval k = shared Acc(1)\nadd(k)\nval t = spawn("t") {{\n    for i in range({N}) {{ k.v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += g(mine) }}\nprintln("{{await t}} {{z}}")'), False)
    # Two threads under one lock that the code of `g` gives to its own task.
    out['one_own_lock_for_a_task'] = (CUR + HEAD + 'func g() -> Int {\n    val m = shared Mutex[shared Acc](cur)\n    val t = spawn("in") { return in_lock(m) }\n    val n = in_lock(m)\n    return await t + n\n}\n' + main_of('println("{g()} {z}")'), False)
    out['one_own_lock_named_in_both'] = (CUR + HEAD + main_of(f'val m = shared Mutex[shared Acc](cur)\nval t = spawn("in") {{\n    for i in range({N}) {{ m.lock().get().v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ m.lock().get().v += 1 }}\nprintln("{{await t}} {{z}}")'), False)
    out['own_lock_in_task_peek_beside'] = (CUR + HEAD + main_of(f'val m = shared Mutex[shared Acc](cur)\nval t = spawn("in") {{\n    for i in range({N}) {{ m.lock().get().v += 1 }}\n    return 1\n}}\nfor i in range({N}) {{ z += peek() }}\nprintln("{{await t}} {{z}}")'), True)
    out['own_lock_by_callee_in_task_peek_beside'] = (CUR + HEAD + main_of(f'val m = shared Mutex[shared Acc](cur)\nval t = spawn("in") {{\n    for i in range({N}) {{ in_lock(m) }}\n    return 1\n}}\nfor i in range({N}) {{ z += peek() }}\nprintln("{{await t}} {{z}}")'), True)
    # Turns of a parallel loop.
    out['turns_own_lock'] = (CUR + HEAD + 'func g() {\n    val m = Mutex[shared Acc](cur)\n    m.lock().get().v += 1\n}\n' + main_of(f'for i in range({N}) parallel {{ g() }}\nprintln("{{cur.v}} {{z}}")'), True)
    out['turns_lock_global'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + main_of(f'for i in range({N}) parallel {{ val n = g() }}\nprintln("{{cur.v}} {{z}}")'), False)
    out['turns_lock_global_and_peek'] = (VAL + 'val GL = Mutex(cur)\n' + HEAD + wr('g', 'GL') + main_of(f'for i in range({N}) parallel {{\n    val n = g()\n    val k = peek()\n}}\nprintln("{{cur.v}} {{z}}")'), True)
    return out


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
    for name, cell in more().items():
        out[f'more.{name}'] = cell
    return out


# Refused though correct, each line with its reason. A cell that is accepted
# is to be taken off.
OVER = ()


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
    for _ in range(3):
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
