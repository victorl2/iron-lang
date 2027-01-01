#!/usr/bin/env python3
"""Storage that ends beside tasks that read it (#2339).

    task_loans_fuzz.py IRONC FIRST LAST [--jobs N] [--run N] [--show SEED]

Random programs that make storage (`heap` values, values in an arena, objects
behind a `shared` handle), point into it (a pointer, a copy of one, a `var`
given another on one path, two fields of an object), start tasks that read
through some of that, move their handles, await them, and end the storage,
at the top level, on one path of an `if`, or in the body of a loop.

The model knows, on each path, what every pointer points to and which tasks
run. An end is wrong when on some path a task that runs reads the storage.
The checker must refuse a program exactly when it has a wrong end, with
E0376 only, and at wrong ends only. `--run N` also builds the first N
accepted programs without the checker and runs them.
"""
import argparse
import concurrent.futures
import os
import random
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
object Pair {
    val a: *World
    val b: *World
    val n: Int
}
func wipe(a: Arena) { a.reset() }
func on(n: Int) -> Bool { return n % 2 == 1 }
'''


class Program:
    def __init__(self, seed):
        self.r = random.Random(seed * 7919 + 2339)
        self.lines = []
        self.indent = 1
        self.n = 0
        self.heap, self.arenas, self.handles = [], [], []
        self.objects = set()    # what a `shared` handle is the only holder of
        self.places = {}     # an expression of type *World -> may be read by a task
        self.pairs = []
        self.tasks = []      # handles that can be awaited here
        # One state for each path: what each pointer points to, what ended,
        # and for each handle the storage its task reads.
        self.paths = [{'to': {}, 'gone': set(), 'run': {}, 'flag': None}]
        # A condition the program tests more than once, half of the time.
        self.flag = self.r.random() < 0.5
        if self.flag:
            self.line(f'val flag = on({self.r.randint(1, 9)})')
            self.paths = [{'to': {}, 'gone': set(), 'run': {}, 'flag': f} for f in (True, False)]
        self.wrong = set()

    def name(self, stem):
        self.n += 1
        return f'{stem}{self.n}'

    def line(self, text):
        self.lines.append('    ' * self.indent + text)

    def at(self):
        """The number of the next line (`func main() {` is one too)."""
        return len(HEAD.splitlines()) + 1 + len(self.lines) + 1

    def usable(self):
        """The pointers that no path has left dangling."""
        return [p for p in self.places
                if all(not (path['to'][p] & path['gone']) for path in self.paths)]

    def guard(self, chance):
        """Which value of the flag something is done for (None: both)."""
        return self.r.random() < 0.5 if self.flag and self.r.random() < chance else None

    # -- what a program does
    def storage(self):
        kind = self.r.choice(['heap', 'heap', 'arena', 'shared'])
        v = self.r.randint(1, 99)
        if kind == 'heap':
            w = self.name('w')
            self.line(f'val {w} = heap World({v})')
            self.heap.append(w)
            s, place = w, w
        elif kind == 'arena':
            if not self.arenas or self.r.random() < 0.4:
                a = self.name('a')
                self.line(f'val {a} = Arena(4096)')
                self.arenas.append([a, 0])
            a = self.r.choice(self.arenas)
            w = self.name('v')
            self.line(f'val {w} = heap(in: {a[0]}) World({v})')
            s, place = f'{a[0]}:{a[1]}', w
        else:
            h = self.name('h')
            self.line(f'var {h} = shared Outer({v})')
            self.handles.append([h, 0])
            s, place = f'{h}:0', f'{h}.w'
            self.objects.add(s)
        p = self.name('p')
        self.line(f'val {p}: *World = {place}')
        self.point(p, lambda path: {s})

    def point(self, p, what):
        self.places[p] = True
        for path in self.paths:
            path['to'][p] = set(what(path))

    def pointer(self):
        src = self.usable()
        if not src:
            return
        how = self.r.choice(['copy', 'pair', 'pair', 'var'])
        if how == 'copy':
            q, p = self.r.choice(src), self.name('p')
            self.line(f'val {p} = {q}')
            self.point(p, lambda path: path['to'][q])
        elif how == 'pair':
            x, y, r = self.r.choice(src), self.r.choice(src), self.name('r')
            self.line(f'val {r} = Pair({x}, {y}, {self.n})')
            self.pairs.append(r)
            self.point(f'{r}.a', lambda path: path['to'][x])
            self.point(f'{r}.b', lambda path: path['to'][y])
        else:
            # Not a pointer into the object of a `shared` handle: that the
            # handle is replaced is not followed for one that may point
            # elsewhere, with a task or without (#4228).
            src = [p for p in src if not any(s in path['to'][p] for path in self.paths for s in self.objects)]
            if not src:
                return
            x, y, q, p = self.r.choice(src), self.r.choice(src), self.name('q'), self.name('p')
            self.line(f'var {q} = {x}')
            self.line(f'if on({self.r.randint(1, 9)}) {{ {q} = {y} }}')
            self.line(f'val {p} = {q}')
            fork = []
            for path in self.paths:
                for z in (x, y):
                    fork.append({'to': {**path['to'], p: set(path['to'][z])}, 'gone': set(path['gone']),
                                 'run': dict(path['run']), 'flag': path['flag']})
            self.paths = fork
            self.places[p] = True

    def task(self):
        where = self.guard(0.5)
        # (What dangles where the flag is not `where` is not read: B1 does not
        # carry a condition known before the task into its body: #4229.)
        src = self.usable()
        if not src:
            return
        uses = self.r.sample(src, min(len(src), self.r.choice([1, 1, 2])))
        reads = ' + '.join(f'{u}.seed' for u in uses)
        if self.pairs and self.r.random() < 0.3:
            reads += f' + {self.r.choice(self.pairs)}.n'      # reads no pointer
        t = self.name('t')
        body = f'return {reads}'
        if where is not None:
            does, other = ('', 'not ') if where else ('not ', '')
            body = self.r.choice([f'if {does}flag {{ return {reads} }}; return 1',
                                  f'if {other}flag {{ return 1 }}; return {reads}',
                                  f'if {other}flag {{ return 1 }} else {{ return {reads} }}'])
        body = body.split('; ')
        how = self.r.choice(['plain', 'plain', 'plain', 'inner', 'var'])
        word = 'var' if how == 'var' else 'val'
        if how == 'inner':
            self.line(f'{word} {t} = spawn("{t}") {{')
            self.line('    val u = spawn("inner") {')
            for b in body:
                self.line('        ' + b)
            self.line('    }')
            self.line('    return await u')
            self.line('}')
        else:
            self.line(f'{word} {t} = spawn("{t}") {{')
            for b in body:
                self.line('    ' + b)
            self.line('}')
        self.tasks.append(t)
        for path in self.paths:
            runs = where is None or path['flag'] is where
            path['run'][t] = set().union(*(path['to'][u] for u in uses)) if runs else set()

    def move(self):
        if not self.tasks:
            return
        t, u = self.r.choice(self.tasks), self.name('t')
        self.line(f'val {u} = {t}.take()')
        self.tasks[self.tasks.index(t)] = u
        for path in self.paths:
            path['run'][u] = path['run'].pop(t)

    def wait(self, t=None):
        if not self.tasks:
            return
        t = t or self.r.choice(self.tasks)
        self.tasks.remove(t)
        self.line(f'println("{{await {t} > 0}}")')
        for path in self.paths:
            del path['run'][t]

    def end(self):
        what = ([('heap', w) for w in self.heap] + [('arena', a) for a in self.arenas] +
                [('shared', h) for h in self.handles])
        if not what:
            return
        kind, x = self.r.choice(what)
        if kind == 'heap':
            self.heap.remove(x)
            text, gone = f'free {x}', x
        elif kind == 'arena':
            gone = f'{x[0]}:{x[1]}'
            x[1] += 1
            text = self.r.choice([f'{x[0]}.reset()', f'wipe({x[0]})'])
        else:
            gone = f'{x[0]}:{x[1]}'
            x[1] += 1
            text = f'{x[0]} = shared Outer({self.r.randint(1, 99)})'
        some = self.r.random() < 0.25 and len(self.paths) < 32
        if some and kind != 'heap':       # (what it names afterwards depends on the path)
            (self.arenas if kind == 'arena' else self.handles).remove(x)
        where = self.guard(0.8) if some else None
        if some:
            test = f'on({self.r.randint(1, 9)})' if where is None else 'flag' if where else 'not flag'
            self.line(f'if {test} {{')
            self.indent += 1
        here = [path for path in self.paths if where is None or path['flag'] is where]
        if any(gone in uses for path in here for uses in path['run'].values()):
            self.wrong.add(self.at())
        self.line(text)
        if some:
            self.indent -= 1
            self.line('}')
            if where is None:
                here = [{'to': dict(p['to']), 'gone': set(p['gone']), 'run': dict(p['run']), 'flag': p['flag']}
                        for p in self.paths]
                self.paths += here
            for path in here:
                path['gone'].add(gone)
        else:
            for path in self.paths:
                path['gone'].add(gone)

    def text(self):
        loop = self.r.random() < 0.2
        if loop:
            self.line('for turn in range(2) {')
            self.indent += 1
        self.storage()
        for _ in range(self.r.randint(6, 14)):
            if len(self.paths) > 16:
                break
            self.r.choice([self.storage, self.pointer, self.pointer, self.task, self.task, self.task, self.move,
                           self.wait, self.wait, self.end, self.end])()
        for t in list(self.tasks):
            self.wait(t)
        if loop:
            self.indent -= 1
            self.line('}')
        return HEAD + 'func main() {\n' + '\n'.join(self.lines) + '\n}\n'


def judge(ironc, tmp, seed, run):
    p = Program(seed)
    text = p.text()
    path = os.path.join(tmp, f's{seed}.iron')
    with open(path, 'w') as f:
        f.write(text)
    r = subprocess.run([ironc, 'check', path], capture_output=True, text=True, timeout=120)
    out = r.stdout + r.stderr
    found = [(c, int(n)) for c, n in re.findall(r'^error\[(E\d+)\].*\n\s+--> .*:(\d+):\d+$', out, re.M)]
    wrong = ''
    if r.returncode not in (0, 1):
        wrong = f'the compiler ended with {r.returncode}'
    elif [c for c, _ in found if c != 'E0376']:
        wrong = f'another error: {found}'
    elif p.wrong and not found:
        wrong = f'accepted, and the end on line {sorted(p.wrong)} is wrong'
    elif {n for _, n in found} - p.wrong:
        wrong = f'refused at {found}, wrong are {sorted(p.wrong)}'
    elif r.returncode != (1 if found else 0):
        wrong = f'exit {r.returncode} with {found}'
    elif run and not p.wrong:
        exe = path[:-5]
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True,
                           timeout=240)
        e = subprocess.run([exe], capture_output=True, text=True, timeout=60) if b.returncode == 0 else b
        if e.returncode:
            wrong = f'accepted, and the run fails: {e.stdout + e.stderr}'
        if b.returncode == 0:
            os.unlink(exe)
    os.unlink(path)
    return seed, bool(p.wrong), wrong, text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('first', type=int)
    ap.add_argument('last', type=int)
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--run', type=int, default=0)
    ap.add_argument('--show', type=int)
    a = ap.parse_args()
    if a.show is not None:
        print(Program(a.show).text())
        return 0
    ironc = os.path.abspath(a.ironc)
    bad = refuse = 0
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for seed, wrong_end, wrong, text in pool.map(
                lambda s: judge(ironc, tmp, s, s < a.first + a.run), range(a.first, a.last + 1)):
            refuse += wrong_end
            if wrong:
                bad += 1
                if bad <= 5:
                    print(f'seed {seed}: {wrong}\n{text[len(HEAD):]}')
                else:
                    print(f'seed {seed}: {wrong}')
    n = a.last - a.first + 1
    print(f'{n} programs: {refuse} to refuse, {n - refuse} to accept, {bad} judged wrong')
    return 1 if bad or not refuse or refuse == n else 0


if __name__ == '__main__':
    sys.exit(main())
