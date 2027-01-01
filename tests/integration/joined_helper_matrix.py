#!/usr/bin/env python3
"""A helper whose task is over before it returns, by what its caller does (#1840).

Such a call is, for the caller, a use of the handle for as long as it lasts:
what the same helper is when it does the work itself. That twin is the oracle.
Every caller below is checked with the twin and with each way of starting the
task and waiting for it, and the verdicts must be the same: a program refused
with the twin and accepted with a task is a hole, the other way round a
correct program refused.

STAYS holds helpers that must go on refusing the call: the task is not
certainly over, or the helper runs beside it code that is not in view. INSIDE
holds helpers that race with their own task when the caller gives one object
twice: those are errors of the helper, and of the marked caller when the
helper is not checked (`off`).

    joined_helper_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = '''object S {
    var n: Int
    var items: [Int]
    init() {
        self.n = 0
        self.items = []
    }
    func bump() { self.n += 1 }
    readonly func peek() -> Int { return self.n }
}
object Holder {
    val s: shared S
}
var G: shared S = shared S()
func inner(s: shared S) -> Int {
    %(effect)s
    return s.n
}
'''

EFFECTS = {
    'read':   'val seen = s.n',
    'peek':   'val seen = s.peek()',
    'write':  's.n += 1',
    'method': 's.bump()',
    'list':   's.items.push(1)',
}

# `go`, by how it does the work. `plain` is the oracle.
HELPERS = {
    'plain':  '{e}\nreturn s.n',
    'plain_copy': 'val c = s\n{c}\nreturn c.n',
    'joined': 'val t = spawn("t") {\n    {e}\n    return s.n\n}\nreturn await t',
    'callee': 'val t = spawn("t") { return inner(s) }\nreturn await t',
    'twice':  'val t = spawn("t") {\n    {e}\n    return s.n\n}\nval a = await t\n'
              'val u = spawn("u") {\n    {e}\n    return s.n\n}\nreturn a + await u',
    'nested': 'val t = spawn("t") {\n    val u = spawn("u") {\n        {e}\n        return s.n\n    }\n'
              '    return await u\n}\nreturn await t',
    'loop':   'var a = 0\nfor k in range(2) {\n    val t = spawn("t") {\n        {e}\n        return s.n\n    }\n'
              '    a += await t\n}\nreturn a',
    'branch': 'if s.n == 0 {\n    val t = spawn("t") {\n        {e}\n        return s.n\n    }\n    return await t\n}\n'
              'return 0',
    'copied': 'val c = s\nval t = spawn("t") {\n    val s = c\n    {e}\n    return s.n\n}\nreturn await t',
    'turns':  'for k in range(2) parallel {\n    {e}\n}\nreturn s.n',
}
READS = ('read', 'peek')
# The oracle of a helper that names the handle again does so too: such a
# function is not one that only reads its parameter.
TWIN = {'copied': 'plain_copy'}

# Statements of `main`; `s` is a new object.
CALLERS = {
    'alone':            'println("{go(s)}")\ns.n += 1\nprintln("{go(s)} {s.n}")',
    'loop':             'for i in range(3) {\n    println("{go(s)}")\n    s.n += 1\n}',
    'of_field':         'val h = Holder(s)\nprintln("{go(h.s)}")\ns.n += 1',
    'of_element':       'val l = [s]\nprintln("{go(l[0])}")\ns.n += 1',
    'of_global':        'println("{go(G)}")\nG.n += 1',
    'mid':              'println("{mid(s)}")\ns.n += 1',
    'in_lambda':        'val f = func() -> Int { return go(s) }\nprintln("{f()}")\ns.n += 1',
    'mapped':           'val r = [s].map(func(x: shared S) -> Int { return go(x) })\nprintln("{r[0]}")\ns.n += 1',
    'awaited':          'val h = spawn("h") { return go(s) }\nprintln("{await h}")\ns.n += 1',
    'beside_write':     'val h = spawn("h") { s.n += 1 return 0 }\nprintln("{go(s)}")\nawait h',
    'beside_read':      'val h = spawn("h") { return s.n }\nprintln("{go(s)}")\nawait h',
    'beside_copy':      'val b = s\nval h = spawn("h") { b.n += 1 return 0 }\nprintln("{go(s)}")\nawait h',
    'beside_copy_read': 'val b = s\nval h = spawn("h") { return b.n }\nprintln("{go(s)}")\nawait h',
    'beside_field':     'val o = Holder(s)\nval h = spawn("h") { o.s.n += 1 return 0 }\nprintln("{go(s)}")\nawait h',
    'beside_field_read': 'val o = Holder(s)\nval h = spawn("h") { return o.s.n }\nprintln("{go(s)}")\nawait h',
    'beside_call':      'val h = spawn("h") { return look(s) }\nprintln("{go(s)}")\nawait h',
    'beside_other':     'val b = shared S()\nval h = spawn("h") { b.n += 1 return 0 }\nprintln("{go(s)}")\nawait h',
    'beside_left':      'spawn("h") { println("{s.n}") return 0 }\nprintln("{go(s)}")',
    'beside_list':      'val l = [s]\nval h = spawn("h") { return l[0].n }\nprintln("{go(s)}")\nawait h',
    'beside_received':  'val ch = Channel[shared S](1)\nch.send(s)\nval h = spawn("h") { val r = ch.recv() return r.n }\n'
                        'println("{go(s)}")\nawait h',
    'task_and_read':    'val h = spawn("h") { return go(s) }\nprintln("{s.n}")\nawait h',
    'task_and_write':   'val h = spawn("h") { return go(s) }\ns.n += 1\nawait h',
    'task_and_copy':    'val b = s\nval h = spawn("h") { return go(s) }\nprintln("{b.n}")\nawait h',
    'task_and_copy_write': 'val b = s\nval h = spawn("h") { return go(s) }\nb.n += 1\nawait h',
    'task_field':       'val o = Holder(s)\nval h = spawn("h") { return go(o.s) }\ns.n += 1\nawait h',
    'task_field_read':  'val o = Holder(s)\nval h = spawn("h") { return go(o.s) }\nprintln("{s.n}")\nawait h',
    'task_mid':         'val h = spawn("h") { return mid(s) }\nval b = s\nprintln("{b.n}")\nawait h',
    'task_lambda':      'val f = func() -> Int { return go(s) }\nval h = spawn("h") { return f() }\n'
                        'println("{s.n}")\nawait h',
    'two_tasks':        'val h = spawn("h") { return go(s) }\nval i = spawn("i") { return go(s) }\n'
                        'println("{await h} {await i}")',
    'two_calls':        'val h = spawn("h") { return go(s) }\nprintln("{go(s)}")\nawait h',
    'task_loop':        'for i in range(3) {\n    spawn("h") { println("{go(s)}") return 0 }\n}',
    'task_loop_field':  'val o = Holder(s)\nfor i in range(3) {\n    spawn("h") { println("{go(o.s)}") return 0 }\n}',
    'task_loop_new':    'for i in range(3) {\n    val m = shared S()\n    spawn("h") { println("{go(m)}") return 0 }\n}',
    'global_task':      'val h = spawn("h") { return go(G) }\nG.n += 1\nawait h',
    'global_beside':    'val g = G\nval h = spawn("h") { return g.n }\nprintln("{go(G)}")\nawait h',
    'global_copy':      'val g = G\nval h = spawn("h") { return look(s) + G.n }\nprintln("{go(g)}")\nawait h',
    'left':             'leave(s)\nprintln("{s.n}")',
    'left_write':       'leave(s)\ns.n += 1',
    'left_twice':       'leave(s)\nleave(s)',
    'result':           'val h = hand(s)\nprintln("{await h}")\ns.n += 1',
    'result_beside':    'val h = hand(s)\ns.n += 1\nprintln("{await h}")',
    'turns':            'for i in range(3) parallel {\n    println("{go(s)}")\n}',
    'turns_copy':       'val b = s\nfor i in range(3) parallel {\n    println("{go(s)} {b.n}")\n}',
    'turns_field':      'val o = Holder(s)\nfor i in range(3) parallel {\n    println("{go(o.s)}")\n}',
    'turns_own':        'val l = [shared S(), shared S(), shared S()]\nfor i in range(3) parallel {\n'
                        '    println("{go(l[i])}")\n}',
    'turns_one':        'val l = [shared S(), shared S(), shared S()]\nfor i in range(3) parallel {\n'
                        '    println("{go(l[0])}")\n}',
    'turns_new':        'for i in range(3) parallel {\n    val m = shared S()\n    println("{go(m)}")\n}',
    'turns_global':     'for i in range(3) parallel {\n    println("{go(G)}")\n}',
    'turns_mid':        'for i in range(3) parallel {\n    println("{mid(s)}")\n}',
    'turns_mid_one':    'val l = [shared S(), shared S()]\nfor i in range(3) parallel {\n    println("{mid(l[0])}")\n}',
    'turns_other':      'for i in range(3) parallel {\n    val m = shared S()\n    println("{go(m)} {s.n}")\n}',
}
AROUND = '''func look(s: shared S) -> Int { return s.n }
func mid(s: shared S) -> Int { return go(s) + 1 }
func leave(s: shared S) {
    spawn("left") {
        println("{go(s)}")
        return 0
    }
}
func hand(s: shared S) -> Task[Int] {
    val t = spawn("handed") { return go(s) }
    return t.take()
}
'''

# Helpers that must keep `task(s)`: (more parameters, body, more arguments).
STAYS = {
    'not_awaited':   ('', 'val t = spawn("t") { s.n += 1 return 0 }\nprintln("x")\nreturn 0', ''),
    'some_ways':     (', c: Bool', 'val t = spawn("t") { s.n += 1 return 0 }\nif c { return await t }\nreturn 0', ', false'),
    'leaves_inner':  ('', 'val t = spawn("t") {\n    spawn("u") { s.n += 1 return 0 }\n    return 0\n}\nreturn await t', ''),
    'function':      (', f: func() -> Void', 'val t = spawn("t") { s.n += 1 return 0 }\nf()\nreturn await t',
                      ', func() { println("f") }'),
    'function_given': (', f: func() -> Void', 'val t = spawn("t") { s.n += 1 return 0 }\nrun(f)\nreturn await t',
                       ', func() { println("f") }'),
    'function_kept': (', k: Kept', 'val t = spawn("t") { s.n += 1 return 0 }\nk.f()\nreturn await t',
                      ', Kept(func() { println("f") })'),
    'global_function': ('', 'val t = spawn("t") { s.n += 1 return 0 }\nHOOK()\nreturn await t', ''),
    'interface':     (', var w: Work', 'val t = spawn("t") { s.n += 1 return 0 }\nw.work()\nreturn await t', ', w'),
    'interface_given': (', var w: Work', 'val t = spawn("t") { s.n += 1 return 0 }\ndo_work(w)\nreturn await t', ', w'),
    # A parameter that may be a place in the object.
    'var_scalar':    (', var p: Int', 'val t = spawn("t") { s.n += 1 return 0 }\np += 1\nreturn await t', ', s.n'),
    'var_list':      (', var p: [Int]', 'val t = spawn("t") { s.items.push(1) return 0 }\np.push(1)\nreturn await t',
                      ', s.items'),
    'lent_list':     (', p: [Int]', 'val t = spawn("t") { s.items.push(1) return 0 }\nprintln("{p.len()}")\n'
                      'return await t', ', s.items'),
    'lent_elsewhere': (', p: [Int]', 'val t = spawn("t") { s.items.push(1) return 0 }\nprintln("{p.len()}")\n'
                       'return await t', ', [1]'),
    'drop_block':    ('', 'val t = spawn("t") { s.n += 1 return 0 }\nif true { val g = Ends(1) }\nreturn await t', ''),
    'function_in_task': (', f: threadsafe func() -> Void',
                         'val t = spawn("t") { f() s.n += 1 return 0 }\nreturn await t', ', func() { println("f") }'),
}
# Helpers whose call is accepted: parameters that are no part of the object.
PASSES = {
    'scalars':  (', k: Int, name: String', 'val t = spawn("t") { s.n += k return 0 }\nprintln(name)\nreturn await t',
                 ', 2, "x"'),
    'settings': (', c: Settings', 'val t = spawn("t") { s.n += c.k return 0 }\nprintln("{c.k}")\nreturn await t',
                 ', Settings(3)'),
    'taken':    ('', 'val t = spawn("t") { s.n += 1 return 0 }\nval u = t.take()\nreturn await u', ''),
}
STAY_DECLS = '''object Settings { val k: Int }
interface Work { func work() }
object Quiet impl Work {
    val k: Int
    func work() { println("w") }
}
func do_work(var w: Work) { w.work() }
object Kept { val f: func() -> Void }
func run(f: func() -> Void) { f() }
val HOOK: func() -> Void = func() { println("hook") }
object Ends {
    val k: Int
    drop { println("end") }
}
'''


# Helpers that touch, beside the task, an object that may be the task's: the
# caller is told nothing, so the helper itself must be refused.
# (more parameters, what the task does, what runs beside it)
INSIDE = {
    'same':        ('', 's.n += 1', 's.n += 1'),
    'parameter':   (', b: shared S', 's.n += 1', 'b.n += 1'),
    'read':        (', b: shared S', 's.n += 1', 'println("{b.n}")'),
    'task_reads':  (', b: shared S', 'println("{s.n}")', 'b.n += 1'),
    'call':        (', b: shared S', 's.n += 1', 'b.bump()'),
    'given':       (', b: shared S', 's.n += 1', 'println("{inner(b)}")'),
    'field':       (', b: Holder', 's.n += 1', 'b.s.n += 1'),
    'task_field':  (', b: Holder', 'b.s.n += 1', 's.n += 1'),
    'element':     (', b: [shared S]', 's.n += 1', 'val e = b[0]\ne.n += 1'),
    'map':         (', b: Map[Int, shared S]', 's.n += 1', 'val e = b.get(0)\nif e != null { e.bump() }'),
    'global':      ('', 's.n += 1', 'G.n += 1'),
    'global_call': ('', 's.n += 1', 'bump_global()'),
    'drop_global': ('', 's.n += 1', 'ends()'),
    'drop_field':  (', b: shared S', 's.n += 1', 'ends_with(b)'),
    'second_task': (', b: shared S', 's.n += 1', 'val u = spawn("u") { b.n += 1 return 0 }\nawait u'),
}
INSIDE_CALL = 'val s = shared S()\nval h = Holder(s)\nval l = [s]\nvar m = Map[Int, shared S]()\nm.put(0, s)'
INSIDE_GIVEN = {', b: Holder': 'h', ', b: [shared S]': 'l', ', b: Map[Int, shared S]': 'm'}
INSIDE_DECLS = '''func bump_global() { G.n += 1 }
object Ends {
    val k: Int
    drop { G.n += 1 }
}
object EndsWith {
    val s: shared S
    drop { self.s.n += 1 }
}
func ends() { val e = Ends(2) }
func ends_with(b: shared S) { val e = EndsWith(b) }
'''


def indent(text, by='    '):
    return '\n'.join(by + l if l else l for l in text.split('\n'))


def program(effect, helper, caller):
    e = EFFECTS[effect]
    body = '\n'.join(re.match(r' *', l).group() + l.strip().replace('{e}', e).replace('{c}', re.sub(r'\bs\.', 'c.', e))
                     for l in HELPERS[helper].split('\n'))
    return (PRELUDE % {'effect': e} + 'func go(s: shared S) -> Int {\n' + indent(body) + '\n}\n' + AROUND +
            'func main() {\n    val s = shared S()\n' + indent(CALLERS[caller]) + '\n}\n')


def stay_program(name):
    more, body, given = {**STAYS, **PASSES}[name]
    return (PRELUDE % {'effect': EFFECTS['write']} + STAY_DECLS + 'func go(s: shared S' + more + ') -> Int {\n' +
            indent(body) + '\n}\nfunc main() {\n    val s = shared S()\n    var w: Work = Quiet(1)\n    println("{go(s' + given + ')}")\n}\n')


# A method that does it with `self`, or beside `self`: the object a handle
# shares is not compared with `self`.
RECEIVERS = {
    'self_in_task':   ('', 'self.n += 1', 'println("x")', 's.work()'),
    'self_beside':    ('o: shared M', 'o.n += 1', 'self.n += 1', 's.work(s)'),
    'self_far':       ('o: shared M', 'o.n += 1', 'self.bump()', 'both(s, s)'),
}


def receiver_program(name):
    params, task, beside, call = RECEIVERS[name]
    work = ('func work(' + params + ') -> Int {\n' +
            indent('val t = spawn("t") {\n    ' + task + '\n    return 0\n}\n' + beside + '\nreturn await t') + '\n}')
    return ('object M {\n    var n: Int\n    init() { self.n = 0 }\n    func bump() { self.n += 1 }\n' + indent(work) +
            '\n}\n' + ('func both(a: shared M, b: shared M) -> Int { return a.work(b) }\n' if 'both' in call else '') +
            'func main() {\n    val s = shared M()\n    println("{' + call + '}")\n}\n')


def inside_program(name):
    more, task, beside = INSIDE[name]
    given = {'': '', ', b: shared S': ', s'}.get(more, ', ' + INSIDE_GIVEN.get(more, ''))
    return (PRELUDE % {'effect': EFFECTS['write']} + INSIDE_DECLS + 'func go(s: shared S' + more + ') -> Int {\n' +
            indent('val t = spawn("t") {\n    ' + task + '\n    return 0\n}\n' + beside + '\nreturn await t') +
            '\n}\n//iron:borrow\nfunc main() {\n' + indent(INSIDE_CALL) + '\n    println("{go(s' + given + ')}")\n}\n')


def cells():
    for ef in EFFECTS:
        for hn in HELPERS:
            if hn == 'turns' and ef not in READS:
                continue
            for cn in CALLERS:
                yield ef, hn, cn


MODES = (['--borrow-check=on'], ['--borrow-check=strict'], ['--borrow-check=off'])


def verdict(ironc, path):
    out = []
    for m in MODES:
        r = subprocess.run([ironc, 'check', '--no-cache', *m, path], capture_output=True, text=True)
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', r.stdout + r.stderr)))
        if r.returncode not in (0, 1) or (r.returncode and not codes):
            codes = ['crash %d' % r.returncode]
        out.append(' '.join(codes) or 'ok')
    return tuple(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=int(os.environ.get('IRON_TEST_JOBS', '4')))
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    progs = {'.'.join(c): program(*c) for c in cells()}
    progs.update({'stays.' + n: stay_program(n) for n in STAYS})
    progs.update({'stays.' + n: receiver_program(n) for n in RECEIVERS})
    progs.update({'passes.' + n: stay_program(n) for n in PASSES})
    progs.update({'inside.' + n: inside_program(n) for n in INSIDE})
    wanted = {n for n in progs if a.k in n}
    wanted |= {f'{n.split(".")[0]}.{twin}.{n.split(".")[2]}' for n in wanted
               if n.split('.')[0] in EFFECTS for twin in ('plain', 'plain_copy')}
    with tempfile.TemporaryDirectory() as tmp:
        d = a.keep or tmp
        os.makedirs(d, exist_ok=True)

        def one(n):
            p = os.path.join(d, n + '.iron')
            with open(p, 'w') as f:
                f.write(progs[n])
            return verdict(a.ironc, p)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            got = dict(zip(sorted(wanted), ex.map(one, sorted(wanted))))
    bad, accepted = 0, 0
    for n, v in got.items():
        if a.list:
            print(n, v)
        if n.split('.')[0] in ('stays', 'inside'):
            modes = v if n.startswith('inside.') else v[:2]
            if not all('E0379' in m or 'E0380' in m for m in modes):
                bad += 1
                print(f'FAIL {n}: {v}, must be refused')
            continue
        if n.startswith('passes.'):
            if v != ('ok',) * 3:
                bad += 1
                print(f'FAIL {n}: {v}, must be accepted')
            continue
        ef, hn, cn = n.split('.')
        accepted += v[0] == 'ok'
        if hn.startswith('plain'):
            continue
        twin = got[f'{ef}.{TWIN.get(hn, "plain")}.{cn}']
        for mode, mine, his in zip(MODES, v, twin):
            if (mine == 'ok') != (his == 'ok'):
                bad += 1
                print(f'FAIL {n} {mode[0]}: {mine}, and {his} when the helper starts no task')
    # Both kinds of verdict must be there, or the comparison says nothing.
    if not a.k and not (accepted and accepted < len(got) // 2):
        bad += 1
        print(f'FAIL {accepted} of {len(got)} accepted')
    print(f'{len(got)} programs, {accepted} accepted, {bad} failures')
    if not bad:
        print('joined_helper_matrix OK')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
