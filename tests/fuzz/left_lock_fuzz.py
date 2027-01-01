#!/usr/bin/env python3
"""Tasks that a call leaves running, and the locks their objects are in (#3702).

    left_lock_fuzz.py IRONC FIRST COUNT [-jN] [--show SEED]

`main` makes objects and puts them in locks: each lock is a field of a
`shared Bx`. It then uses them, some by a call that leaves a task running
which reaches the object through a function value or an interface value made
in the callee, so that no caller can name the lock. No task is awaited: each
runs beside all that comes after it.

Whether two uses race is known by how the program is made: they meet at one
object, one of them is of a task, one writes, and they are not under one lock.

  - a program with a race is refused with E0379 or E0380, and nothing else;
  - a program where each object is in one lock and has no name outside it is
    accepted. (One where some object of the type has another name may be
    refused with no race: the locks then need names.)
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
object D {
    val c: shared Cell
    val n: Int
}
threadsafe interface Sv {
    readonly func put()
    readonly func get() -> Int
}
object Bx impl Sv {
    val m: Mutex[D]
    init(v: D) { self.m = Mutex(v) }
    readonly func put() { self.m.lock().get().c.v += 1 }
    readonly func get() -> Int { return self.m.lock().get().c.v }
}
object By impl Sv {
    val b: shared Bx
    readonly func put() { self.b.put() }
    readonly func get() -> Int { return self.b.get() }
}
func eat(n: Int) {}
object Hook { val f: threadsafe func() -> Void }
func put_of(b: shared Bx) -> threadsafe func() -> Void { return func() { b.put() } }
func get_of(b: shared Bx) -> threadsafe func() -> Void { return func() { eat(b.get()) } }
func sv_of(b: shared Bx) -> Sv { return By(b) }
func wr(c: shared Cell) { c.v += 1 }
func rd(c: shared Cell) { eat(c.v) }
'''

# How the callee has the lock: the lines before the task, and its body.
FORMS = {
    'value': ('val h = {op}_of(b)', 'h()'),
    'field': ('val h = Hook({op}_of(b))', 'h.f()'),
    'iface': ('', 'val s = sv_of(b)\n        {iface}'),
    'made': ('', 'val h = {op}_of(b)\n        h()'),
    'copied': ('val g = {op}_of(b)\n    val h = g', 'h()'),
}
CALLS = {'put': 'b.put()', 'get': 'eat(b.get())'}


def leaver(form, op, k):
    """The function `go<k>` that leaves the task, and those above it: `up`
    more calls, or a method."""
    before, body = FORMS[form]
    iface = 's.put()' if op == 'put' else 'eat(s.get())'
    before, body = before.replace('{op}', op), body.replace('{op}', op).replace('{iface}', iface)
    return (f'func go{k}(b: shared Bx) {{\n    {before}\n    spawn("t{k}") {{\n        {body}\n    }}\n}}\n'
            f'func on{k}(b: shared Bx) {{ go{k}(b) }}\n'
            f'object Wk{k} {{\n    val b: shared Bx\n    readonly func run() {{ on{k}(self.b) }}\n}}\n')


def make(seed):
    """The program, whether it has a race, and whether every object is in one
    lock and has no other name."""
    r = random.Random(seed)
    cells = r.randint(1, 3)
    named = [r.random() < 0.35 for _ in range(cells)]     # `c<i>` outside a lock
    locks = []                                            # lock -> object
    lines = [f'val c{i} = shared Cell({i})' for i in range(cells) if named[i]]
    for i in range(cells):
        for _ in range(r.choice((1, 1, 2)) if named[i] else 1):
            lines.append(f'val b{len(locks)} = shared Bx(D({f"c{i}" if named[i] else f"shared Cell({i})"}, 1))')
            locks.append(i)
    decls, uses, k = [], [], 0          # uses: (object, lock or None, writes, of a task, turns)
    for _ in range(r.randint(2, 5)):
        kind, op = r.choice(('left', 'left', 'left', 'direct', 'value', 'outside')), r.choice(('put', 'put', 'get'))
        j = r.randrange(len(locks))
        again = r.random() < 0.25
        if kind == 'outside' and any(named):
            i = r.choice([i for i in range(cells) if named[i]])
            line, use = f'{"wr" if op == "put" else "rd"}(c{i})', (i, None, op == 'put', False)
        elif kind == 'left':
            decls.append(leaver(r.choice(sorted(FORMS)), op, k))
            line = r.choice((f'go{k}(b{j})', f'on{k}(b{j})', f'Wk{k}(b{j}).run()'))
            use = (locks[j], j, op == 'put', True)
            k += 1
        elif kind == 'value':
            line, use = f'val f{len(lines)} = {op}_of(b{j})\nf{len(lines)}()', (locks[j], j, op == 'put', False)
        else:
            line, use = CALLS[op].replace('b.', f'b{j}.'), (locks[j], j, op == 'put', False)
        lines.append(f'for i in range(2) {{\n{line}\n}}' if again else line)
        uses.append(use)
    # (A use again on the next turn of its loop is under the lock it was under.)
    race = any(a[3] and a[0] == b[0] and (a[2] or b[2]) and (a[1] is None or a[1] != b[1])
               for n, a in enumerate(uses) for b in uses[n + 1:])
    body = '\n'.join(lines).replace('\n', '\n    ')
    return HEAD + ''.join(decls) + f'func main() {{\n    {body}\n}}\n', race, not any(named)


def check(ironc, tmp, seed):
    text, race, one = make(seed)
    path = os.path.join(tmp, f'{seed}.iron')
    with open(path, 'w') as f:
        f.write(text)
    answers = []
    for mode in ('on', 'strict'):
        p = subprocess.run([ironc, 'check', path, f'--borrow-check={mode}'], capture_output=True, text=True, timeout=300)
        codes = set(re.findall(r'^error\[(E\d+)\]', p.stdout + p.stderr, re.M))
        if (p.returncode != 0) != bool(codes) or codes - {'E0379', 'E0380'}:
            answers.append(f'{mode}: exit {p.returncode} {sorted(codes)}')
        elif race and not codes:
            answers.append(f'{mode}: a race is accepted')
        elif one and codes:
            answers.append(f'{mode}: refused, each object is in one lock')
        kept = not codes
    os.remove(path)
    return seed, race, one, kept, answers


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('first', type=int)
    ap.add_argument('count', type=int)
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--show', type=int)
    a = ap.parse_args()
    if a.show is not None:
        text, race, one = make(a.show)
        print(text + f'-- race: {race}, one lock each: {one}')
        return 0
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory(prefix='left_lock_') as tmp, concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        rows = list(pool.map(lambda s: check(ironc, tmp, s), range(a.first, a.first + a.count)))
    wrong = [r for r in rows if r[4]]
    for seed, _, _, _, answers in wrong[:20]:
        print(f'seed {seed}: ' + '; '.join(answers))
    races = sum(r[1] for r in rows)
    ones = sum(r[2] for r in rows)
    over = sum(not r[1] and not r[2] and not r[3] for r in rows)
    print(f'left_lock_fuzz{"" if wrong else " OK"}: {len(rows)} programs, {races} with a race, {ones} with one lock for each '
          f'object, {over} refused with no race where a lock needs its name, {len(wrong)} wrong')
    return 1 if wrong or not races or not ones else 0


if __name__ == '__main__':
    sys.exit(main())
