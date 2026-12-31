#!/usr/bin/env python3
"""The name of a lock on the turns of a loop (#3703).

Writes programs with one loop. A turn names a lock by a `val` (an element of a
list, one lock declared outside, or a new one), uses the object in it, starts
tasks that do, awaits them or not, and leaves the turn early or not. The oracle runs the
turns: which tasks are alive at each use, what lock the name is then, and
which object is behind it. Two uses of one object, one of them a write, race when one is
made while the task of the other is alive and the locks are not one.

    turn_lock_names_fuzz.py IRONC [--seeds FIRST COUNT] [--jobs N] [--show SEED]

Fails when a program with a race is accepted, and when more than one in ten of the
others is refused for no reason the documented rule gives ("by the rule": the end of a
handle is not counted as a wait, `if i == 0` is not evaluated, and two cells behind two
locks are taken for one).
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile

HEAD = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
func main() {
    val c = shared Cell(0)
    val one = shared Mutex(c)
    val ms = [shared Mutex(c), shared Mutex(c), shared Mutex(c)]
    var ts: [Task[Int]] = []
'''


def make(seed):
    """The statements of a turn, as tuples."""
    r = random.Random(seed)
    turns = r.randint(1, 3)
    name = r.choice(['element', 'element', 'element', 'one', 'new', 'new_lock'])
    body, tasks = [], []

    def use(who):
        return (who, r.choice(['write', 'read']), r.choice(['m', 'm', 'm', 'one']))
    for _ in range(r.randint(2, 6)):
        k = r.random()
        if k < 0.4:
            body.append(use('use'))
        elif k < 0.7:
            t = f't{len(tasks)}'
            tasks.append(t)
            body.append(('spawn', t, r.choice(['bound', 'bound', 'free', 'kept']), use('task')))
        elif k < 0.85 and tasks:
            body.append(('await', r.choice(tasks), r.choice([None, None, 0, 1])))
        elif k < 0.95:
            body.append((r.choice(['break', 'continue']), r.randint(0, 2)))
    return turns, name, body, r.choice([None, None, ('use', r.choice(['write', 'read']), 'one')])


def usable(p):
    """Each task is awaited once at most, by a bound handle that is there."""
    awaited, bound = set(), set()
    for s in p[2]:
        if s[0] == 'spawn' and s[2] == 'bound':
            bound.add(s[1])
        if s[0] == 'await':
            if s[1] not in bound or s[1] in awaited:
                return False
            awaited.add(s[1])
    return any(s[0] == 'spawn' for s in p[2])


def text(p):
    turns, name, body, after = p
    code = {'write': '%s.lock().get().v += 1', 'read': 'println("{%s.lock().get().v >= 0}")'}
    init = {'element': 'ms[i]', 'one': 'one', 'new': 'shared Mutex(shared Cell(0))', 'new_lock': 'shared Mutex(c)'}[name]
    out = [f'for i in range({turns}) {{', f'    val m = {init}']
    for s in body:
        if s[0] == 'use':
            out.append('    ' + code[s[1]] % s[2])
        elif s[0] == 'spawn':
            out.append(f'    {"" if s[2] == "free" else "val " + s[1] + " = "}spawn("t") {{')
            out += ['        for k in range(300) { ' + code[s[3][1]] % s[3][2] + ' }', '        return 1', '    }']
            if s[2] == 'kept':
                out.append(f'    ts.push({s[1]}.take())')
        elif s[0] == 'await':
            line = f'println("{{await {s[1]}}}")'
            out.append('    ' + (line if s[2] is None else f'if i == {s[2]} {{ {line} }}'))
        else:
            out.append(f'    if i == {s[1]} {{ {s[0]} }}')
    out.append('}')
    if after:
        out.append(code[after[1]] % after[2])
    return HEAD + ''.join('    ' + l + '\n' for l in out) + '}\n'


def races(p, rule=False):
    """With `rule`, as the documented rule counts: the end of a handle that is not
    awaited waits for nothing, a condition on the turn is not evaluated, and what two
    locks hold is told apart by its type alone."""
    turns, name, body, after = p
    alive = {}                              # (turn, task) -> (object, lock, write)
    found = []

    def place(which, turn):
        if which == 'one' or name == 'one':
            return 'c', 'one'
        return {'element': ('c', ('ms', turn)), 'new': (('own', turn), ('own', turn)),
                'new_lock': ('c', ('new', turn))}[name]

    def access(which, how, turn):
        obj, lock = place(which, turn)
        for other in alive.values():
            if (rule or other[0] == obj) and other[1] != lock and (other[2] or how == 'write'):
                found.append((turn, which))
        return obj, lock, how == 'write'
    for i in range(turns):
        stop = False
        for s in body:
            if s[0] == 'use':
                access(s[2], s[1], i)
            elif s[0] == 'spawn':
                alive[(i, s[1], s[2])] = access(s[3][2], s[3][1], i)
            elif s[0] == 'await' and (s[2] is None or s[2] == i and not rule):
                alive.pop((i, s[1], 'bound'), None)
            elif s[0] in ('break', 'continue') and s[1] == i and not rule:
                stop = s[0] == 'break'
                break
        # (The end of a handle waits for its task.)
        for t in [t for t in alive if t[0] == i and t[2] == 'bound' and not rule]:
            del alive[t]
        if stop:
            break
    if after:
        access(after[2], after[1], None)
    return bool(found)


def one(ironc, work, seed):
    p = make(seed)
    if not usable(p):
        return seed, 'skipped', ''
    path = os.path.join(work, f'{seed}.iron')
    with open(path, 'w') as f:
        f.write(text(p))
    r = subprocess.run([ironc, 'check', path, '--borrow-check=on'], capture_output=True, text=True, timeout=120)
    codes = sorted(set(re.findall(r'^error\[(E\d+)\]', r.stdout + r.stderr, re.M)))
    os.remove(path)
    racy = races(p)
    if codes and codes != ['E0379']:
        return seed, 'other', ','.join(codes)
    if r.returncode and not codes:
        return seed, 'other', f'exit {r.returncode}'
    if codes and not racy and races(p, True):
        return seed, 'by the rule', ''
    return seed, {(True, True): 'refused', (True, False): 'MISSED', (False, True): 'over', (False, False): 'accepted'}[racy, bool(codes)], ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--seeds', nargs=2, type=int, default=[1, 1500])
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--show', type=int)
    a = ap.parse_args()
    if a.show is not None:
        p = make(a.show)
        print(text(p) + f'-- {"a race" if races(p) else "no race"}')
        return 0
    ironc, count = os.path.abspath(a.ironc), {}
    with tempfile.TemporaryDirectory(prefix='turn_locks_') as work, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for seed, what, more in pool.map(lambda s: one(ironc, work, s), range(a.seeds[0], a.seeds[0] + a.seeds[1])):
            count.setdefault(what, []).append(seed)
            if what in ('MISSED', 'other'):
                print(f'{what} seed {seed} {more}')
    print(', '.join(f'{k} {len(v)}' for k, v in sorted(count.items())))
    print('over:', *count.get('over', [])[:40])
    good = len(count.get('accepted', [])) + len(count.get('over', []))
    ok = not count.get('MISSED') and not count.get('other') and len(count.get('over', [])) * 10 <= good
    print('turn_lock_names_fuzz', 'OK' if ok else 'FAILED')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
