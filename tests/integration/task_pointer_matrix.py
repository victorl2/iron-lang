#!/usr/bin/env python3
"""A task reads storage that the function which started it ended (#2339).

    val p: *World = world
    val t = spawn("w") { ch.recv(); println("{p.seed}") }
    free world
    ch.send(1)
    await t

A task uses what its body names until it is awaited, so storage one of those
names points into does not end before the `await` (E0376, rule B1).

ENDS (what ends the storage) by HOLDS (how the task has the pointer, or how
its handle is kept). Each cell is two programs. In one the storage ends while
the task waits on a channel: it must be refused with one E0376, which names
the task and what it uses, with the checker on and strict, and a build without
the checker must stop at the read. In the other the storage ends after the
`await`: it must be accepted in both modes, and print what the task read.
KNOWN names the cells that an older gap leaves accepted.
ALONE has the shapes that do not fit the table.

Usage: task_pointer_matrix.py IRONC [--jobs N] [NAME...]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''object World {
    var seed: Int
    init(seed: Int) { self.seed = seed }
}
object Outer {
    var w: World
    init(n: Int) { self.w = World(n) }
}
object Plain { val seed: Int }
object Two {
    val a: *World
    val b: *World
    val n: Int
}
interface Shape { func cell() -> *World }
object Square impl Shape {
    var w: World
    init(n: Int) { self.w = World(n) }
    func cell() -> *World { return self.w }
}
object Hold {
    var s: Shape
    init(s: Shape) { self.s = s.copy() }
}
object Keep {
    var h: shared Outer
    init(h: shared Outer) { self.h = h }
}
func wipe(a: Arena) { a.reset() }
func swap(var h: shared Outer) { h = shared Outer(7) }
func change(var s: Shape) { s = Square(8) }
'''
ARENA = '    val a = Arena(4096)\n'
IN_ARENA = '    val w = heap(in: a) Plain(42)\n'

# name: (the type pointed to, before the task, the pointer, what ends the storage, words of the message)
ENDS = {
    'free': ('World', '    val w = heap World(42)\n', 'w', 'free w', '`w` is freed'),
    'free_around': ('World', '    val o = heap Outer(42)\n', 'o.w', 'free o', '`o` is freed'),
    'reset': ('Plain', ARENA + IN_ARENA, 'w', 'a.reset()', 'the arena `a` is reset'),
    'reset_callee': ('Plain', ARENA + IN_ARENA, 'w', 'wipe(a)', 'the arena `a` is reset by `wipe`'),
    'restore': ('Plain', ARENA + '    val m = a.save()\n' + IN_ARENA, 'w', 'a.restore(m)',
                'the arena is restored to `m`'),
    'handle': ('World', '    var h = shared Outer(42)\n', 'h.w', 'h = shared Outer(5)',
               'the only handle to a `shared` object, `h`, is replaced'),
    'handle_callee': ('World', '    var h = shared Outer(42)\n', 'h.w', 'swap(h)',
                      'the only handle to a `shared` object, `h`, is replaced'),
    'handle_in_object': ('World', '    var k = Keep(shared Outer(42))\n', 'k.h.w', 'k.h = shared Outer(5)',
                         'is replaced'),
    'payload': ('World', '    var s: Shape = Square(42)\n', 's.cell()', 's = Square(5)',
                'the value of `s` is replaced'),
    'payload_callee': ('World', '    var s: Shape = Square(42)\n', 's.cell()', 'change(s)',
                       'the value of `s` is replaced by `change`'),
    'payload_moved': ('World', '    var s: Shape = Square(42)\n', 's.cell()', 'val z = s.take()',
                      'the value of `s` is replaced'),
    'payload_freed': ('World', '    var b = heap Hold(Square(42))\n', 'b.s.cell()', 'free b', 'is freed'),
}

# Accepted, and stopped at the read: B1 does not follow a pointer into a
# `shared` object once it is in a list, with a task or without one.
KNOWN = {'handle-list', 'handle_callee-list'}


def task(read, t='t', how=''):
    return (f'    {"var" if how == "var" else "val"} {t} = spawn("job"{how if how != "var" else ""}) {{\n'
            f'        ch.recv()\n        {read}\n        return 0\n    }}\n')


def say(value):
    return f'println("{{{value}}}")'


NESTED = 'val u = spawn("inner") { println("{p.seed}") }\n        await u'
MATCH = 'match e {\n            Slot.Has(q) -> println("{q.seed}")\n            Slot.Empty -> println("none")\n        }'
GO = '    ch.send(1)\n'

# name: (declarations; what follows the pointer `p`, a TYPE; the name the task uses; the wait)
HOLDS = {
    'pointer': ('', task(say('p.seed')), 'p', GO + '    await t\n'),
    'copied': ('', '    val q = p\n' + task(say('q.seed')), 'q', GO + '    await t\n'),
    'object': ('object Ref { val p: *TYPE }\n', '    val r = Ref(p)\n' + task(say('r.p.seed')), 'r',
               GO + '    await t\n'),
    'object_method': ('object Ref {\n    val p: *TYPE\n    readonly func get() -> Int { return self.p.seed }\n}\n',
                      '    val r = Ref(p)\n' + task(say('r.get()')), 'r', GO + '    await t\n'),
    'list': ('', '    val ps: [*TYPE] = [p]\n' + task(say('ps[0].seed')), 'ps', GO + '    await t\n'),
    'payload': ('enum Slot { Has(*TYPE), Empty }\n', '    val e = Slot.Has(p)\n' + task(MATCH), 'e',
                GO + '    await t\n'),
    'returned': ('func same(x: *TYPE) -> *TYPE { return x }\n', '    val q = same(p)\n' + task(say('q.seed')), 'q',
                 GO + '    await t\n'),
    'given': ('func read(x: *TYPE) -> Int { return x.seed }\n', task(say('read(p)')), 'p', GO + '    await t\n'),
    'inner_task': ('', task(NESTED), 'p', GO + '    await t\n'),
    'pool': ('', '    val io = Pool("io", 2)\n' + task(say('p.seed'), how=', io'), 'p', GO + '    await t\n'),
    'var_handle': ('', task(say('p.seed'), how='var'), 'p', GO + '    await t\n'),
    'moved_handle': ('', task(say('p.seed')) + '    val t2 = t.take()\n', None, GO + '    await t2\n'),
    'two_tasks': ('', task(say('p.seed')) + task('println("42")', 'other'), 'p',
                  GO + GO + '    await t\n    await other\n'),
}


def cell(end, hold, late):
    kind, before, place, ends, _ = ENDS[end]
    decl, then, _, wait = HOLDS[hold]
    body = '    val ch = Channel[Int](2)\n' + before + f'    val p = {place}\n' * (place.endswith(')'))
    if not place.endswith(')'):
        body += f'    val p: *TYPE = {place}\n'
    body += then + (wait + f'    {ends}\n' if late else f'    {ends}\n' + wait)
    return HEAD + (decl + 'func main() {\n' + body + '}\n').replace('TYPE', kind)


W = '    val w = heap World(42)\n'
P = '    val ch = Channel[Int](2)\n' + W + '    val p: *World = w\n'
T = task(say('p.seed'))
V = '    val ch = Channel[Int](2)\n' + ARENA + IN_ARENA + task(say('w.seed'))
S = '    val ch = Channel[Int](2)\n    var h = shared Outer(42)\n'
# name: (declarations, the body of main, the words of the one E0376, or what an accepted program prints)
ALONE = {
    # the value in the arena itself, by its own name
    'arena_value': ('', V + '    a.reset()\n' + GO + '    await t\n', ['the arena `a` is reset', 'uses `w`'], None),
    'arena_value_after': ('', V + GO + '    await t\n    a.reset()\n', None, '42'),
    'arena_value_parameter': ('func work(a: Arena, ch: Channel[Int]) {\n' + IN_ARENA + task(say('w.seed')) +
                              '    a.reset()\n' + GO + '    await t\n}\n',
                              '    val ch = Channel[Int](1)\n' + ARENA + '    work(a, ch)\n', ['uses `w`'], None),
    # where the end and the `await` stand
    'one_path': ('', P + T + '    val c = w.seed == 42\n    if c { free w }\n' + GO + '    await t\n'
                 '    if not c { free w }\n', ['`w` is freed', '`p`'], None),
    'each_turn': ('', '    val ch = Channel[Int](1)\n    for i in range(2) {\n' + W + '    val p: *World = w\n' + T +
                  '    free w\n' + GO + '    await t\n    }\n', ['`w` is freed', '`p`'], None),
    'each_turn_after': ('', '    val ch = Channel[Int](1)\n    for i in range(2) {\n' + W +
                        '    val p: *World = w\n' + T + GO + '    await t\n    free w\n    }\n', None, '42\n42'),
    'deferred': ('', P + T + '    defer { await t }\n    defer { ch.send(1) }\n    defer free w\n',
                 ['`w` is freed', '`p`'], None),
    'deferred_await': ('', P + T + '    defer { await t }\n' + '    free w\n' + GO, ['`w` is freed', '`p`'], None),
    'deferred_after': ('', P + '    defer free w\n' + T + '    defer { await t }\n' + GO, None, '42'),
    'every_path_awaits': ('', P + T + GO + '    if w.seed > 50 {\n        await t\n        free w\n        return\n'
                          '    }\n    await t\n    free w\n', None, '42'),
    'in_a_lambda': ('', P + '    val f = func() {\n' + T + GO + '    await t\n    }\n    f()\n    free w\n', None, '42'),
    # a condition the task and the end both test
    'other_condition': ('', P + '    val c = w.seed == 41\n' + task('if c { ' + say('p.seed') + ' }') +
                        '    if not c { free w }\n    ch.send(1)\n    await t\n    if c { free w }\n', None, ''),
    'other_condition_leaves': ('', P + '    val c = w.seed == 41\n' + task('if not c { return 0 }\n        ' + say('p.seed')) +
                               '    if not c { free w }\n    ch.send(1)\n    await t\n    if c { free w }\n', None, ''),
    'same_condition': ('', P + '    val c = w.seed == 42\n' + task('if c { ' + say('p.seed') + ' }') +
                       '    if c { free w }\n' + GO + '    await t\n    if not c { free w }\n', ['`w` is freed', '`p`'], None),
    'condition_then_handle': ('', P + '    val c = w.seed == 42\n    var h = shared Outer(7)\n    val s: *World = h.w\n' +
                              task('if c { ' + say('s.seed') + ' }') +
                              '    if c { println("x") }\n    h = shared Outer(8)\n' + GO +
                              '    await t\n    free w\n', ['the only handle', '`s`'], None),
    'elif_other': ('', P + '    val c = w.seed == 41\n    val d = w.seed == 42\n' +
                   task('if c { return 1 } elif d { ' + say('p.seed') + ' } else { return 2 }') +
                   '    if not d { free w }\n' + GO + '    await t\n    if d { free w }\n', None, '42'),
    'elif_same': ('', P + '    val c = w.seed == 41\n    val d = w.seed == 42\n' +
                  task('if c { return 1 } elif d { ' + say('p.seed') + ' } else { return 2 }') +
                  '    if d { free w }\n' + GO + '    await t\n', ['`w` is freed', '`p`'], None),
    'either': ('', P + '    val c = w.seed == 42\n    val d = w.seed == 41\n' +
               task('if c or d { ' + say('p.seed') + ' }') +
               '    if not d { free w }\n' + GO + '    await t\n', ['`w` is freed', '`p`'], None),
    'turn_goes_on': ('', P + '    val c = w.seed == 41\n' +
                     task('for k in range(1) {\n            if c { continue }\n            ' + say('p.seed') +
                          '\n        }') +
                     '    if not c { free w }\n' + GO + '    await t\n', ['`w` is freed', '`p`'], None),
    'lambda_leaves': ('', P + '    val c = w.seed == 41\n' +
                      task('val f = func() -> Int {\n            if c { return 1 }\n            return 0\n        }\n'
                           '        val n = f()\n        ' + say('p.seed + n')) +
                      '    if not c { free w }\n' + GO + '    await t\n', ['`w` is freed', '`p`'], None),
    'condition_of_a_turn': ('', '    val ch = Channel[Int](1)\n    for i in range(2) {\n' + W +
                            '    val p: *World = w\n    val c = i == 1\n' + task('if c { ' + say('p.seed') + ' }') +
                            '    if not c { free w }\n' + GO + '    await t\n    if c { free w }\n    }\n', None, '42'),
    # what the task uses and what it does not
    'both_tasks': ('', P + T + task(say('p.seed'), 't2') + '    free w\n' + GO + GO + '    await t\n    await t2\n',
                   ['`w` is freed', '`p`'], None),
    'this_field': ('', P + '    val v = heap World(3)\n    val r = Two(w, v, 5)\n' + task(say('r.a.seed')) +
                   '    free w\n' + GO + '    await t\n    free v\n', ['`w` is freed', '`r`'], None),
    'other_field': ('', P + '    val v = heap World(3)\n    val r = Two(w, v, 5)\n' + task(say('r.b.seed')) +
                    '    free w\n' + GO + '    await t\n    free v\n', None, '3'),
    'number_field': ('', P + '    val v = heap World(3)\n    val r = Two(w, v, 5)\n' + task(say('r.n')) +
                     '    free w\n' + GO + '    await t\n    free v\n', None, '5'),
    'value_read_before': ('', P + '    val n = p.seed\n' + task(say('n')) + '    free w\n' + GO + '    await t\n', None,
                          '42'),
    'other_storage': ('', P + '    val v = heap World(3)\n' + T + '    free v\n' + GO + '    await t\n    free w\n',
                      None, '42'),
    'pointer_moved_on': ('', '    val ch = Channel[Int](1)\n' + W + '    val v = heap World(3)\n    var q: *World = w\n'
                         '    println("{q.seed}")\n    q = v\n    val p = q\n' + T + '    free w\n' + GO +
                         '    await t\n    free v\n', None, '42\n3'),
    'second_handle': ('', S + '    val k = h\n    val p: *World = h.w\n' + T + '    h = shared Outer(5)\n' + GO +
                      '    await t\n    println("{k.w.seed} {h.w.seed}")\n', None, '42\n42 5'),
    # B2 says it where the task names the value as well
    'both_names': ('', P + task(say('p.seed + w.seed')) + '    free w\n' + GO + '    await t\n', 'E0375', None),
}


def verdict(ironc, path, mode):
    r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True, timeout=120)
    out = r.stdout + r.stderr
    return re.findall(r'^error\[(E\d+)\]: (.*)$', out, re.M), r.returncode


def run(ironc, path, mode, tmp, name):
    exe = os.path.join(tmp, name)
    b = subprocess.run([ironc, 'build', f'--borrow-check={mode}', path, '-o', exe], capture_output=True, text=True,
                       timeout=240)
    if b.returncode:
        return None, b.stdout + b.stderr
    r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    os.unlink(exe)
    return r.returncode, r.stdout.strip() if r.returncode == 0 else r.stdout + r.stderr


def judge(ironc, tmp, name, text, words, prints):
    path = os.path.join(tmp, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    wrong = []
    if name in KNOWN:
        if verdict(ironc, path, 'on')[1]:
            wrong.append('is refused now: take it out of KNOWN')
    for mode in ('on', 'strict'):
        found, code = verdict(ironc, path, mode)
        if name in KNOWN:
            break
        if words is None:
            if code or found:
                wrong.append(f'{mode}: a correct program is refused: {found}')
        elif words == 'E0375':
            if [e[0] for e in found] != ['E0375']:
                wrong.append(f'{mode}: want one E0375, got {found}')
        elif [e[0] for e in found] != ['E0376'] or not all(w in found[0][1] for w in words + ['task `']):
            wrong.append(f'{mode}: want one E0376 with {words}, got {found}')
    code, out = run(ironc, path, 'on' if words is None else 'off', tmp, name)
    if words is None and (code != 0 or out != prints):
        wrong.append(f'printed {out!r} (exit {code}), want {prints!r}')
    if words is not None and (code in (0, None) or 'stale pointer dereference' not in out):
        wrong.append(f'with the checker off it does not stop at the stale read: exit {code}, {out!r}')
    return name, wrong, text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('names', nargs='*')
    ap.add_argument('--jobs', type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    todo = []
    for end, row in ENDS.items():
        for hold, (_, _, uses, _) in HOLDS.items():
            todo.append((f'{end}-{hold}', cell(end, hold, False), [row[4]] + ([f'`{uses}`'] if uses else []), None))
            todo.append((f'{end}-{hold}-after', cell(end, hold, True), None,
                         '42\n42' if hold == 'two_tasks' else '42'))
    for name, (decl, body, words, prints) in ALONE.items():
        todo.append((name, HEAD + decl + 'func main() {\n' + body + '}\n', words, prints))
    if a.names:
        todo = [t for t in todo if t[0] in a.names]
    bad = 0
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for name, wrong, text in pool.map(lambda t: judge(ironc, tmp, *t), todo):
            if wrong:
                bad += 1
                print(f'FAIL {name}\n  ' + '\n  '.join(wrong))
                if a.names:
                    print(text)
    print(f'{len(todo)} programs, {bad} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
