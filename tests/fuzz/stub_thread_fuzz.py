#!/usr/bin/env python3
"""Tasks that reach a library's globals, through its stub and through its source (#1721).

For each seed: a library with generated globals (a `var` some function
writes, a `var` none writes, a list, a `val`, a function value that
captures nothing) and functions and methods that read them, write them and
call each other, some of them private; and a consumer whose functions each
start a task (a `spawn` or a parallel loop) that calls into the library,
directly, through a function of the consumer or through a method. The
consumer is checked twice: against the `.iron-stub` the library's build
wrote, and with the library's source in the same file.

The generator has the model of both. With the source a task is rejected
(E0380) when what it calls may write a global, or may read one that some
function of the program writes, or may call the function value a global
holds (#1763). With the stub the consumer sees no body
of the library, so a read of any global the stub names is rejected: the
stub build rejects everything the source build rejects, and also the read
of a `var` no function writes and of a function value (#1734). Both
verdicts of every function must be the model's.

With `--same-name` the consumer also declares globals with the names of
the library's (a lock, a `val`, a `var` with or without a writer) and
tasks that read its own. Those are other variables: the verdict for the
library's is the same, and the consumer's own are judged by the
consumer's writers. Such a program cannot be written with the library's
source (a name declared twice), so only the stub build is checked. These
come from a random stream of their own.

Usage: stub_thread_fuzz.py IRON_BIN WORK_DIR FIRST_SEED LAST_SEED [--same-name]
"""
import os
import random
import re
import shutil
import subprocess
import sys

KINDS = ['var', 'var', 'list', 'val', 'val', 'val', 'fnval']


class Gen:
    def __init__(self, seed, same_name=False):
        self.r = random.Random(seed)
        self.r2 = random.Random(seed * 7919 + 13)
        self.same_name = same_name
        r = self.r
        self.globals = [r.choice(KINDS) for _ in range(r.randint(2, 5))]
        # Each function: (public, [actions]); an action is ('r', g), ('w', g) or ('c', f).
        self.funcs = []
        count = r.randint(4, 9)
        for i in range(count):
            public = i >= count - 3 or r.random() < 0.4
            self.funcs.append((public, self.actions(i, True)))
        self.methods = [self.actions(count, False) for _ in range(2)]
        self.reads, self.writes = [], []
        for _, acts in self.funcs + [(True, m) for m in self.methods]:
            rd, wr = set(), set()
            for kind, x in acts:
                if kind == 'r':
                    rd.add(x)
                elif kind == 'w':
                    wr.add(x)
                else:
                    rd |= self.reads[x]
                    wr |= self.writes[x]
            self.reads.append(rd)
            self.writes.append(wr)
        self.written = set()
        for _, acts in self.funcs + [(True, m) for m in self.methods]:
            self.written |= {x for kind, x in acts if kind == 'w'}

    def actions(self, earlier, may_write):
        r = self.r
        out = []
        for _ in range(r.randint(1, 2)):
            roll = r.random()
            g = r.randrange(len(self.globals))
            if roll < 0.3 and earlier > 0:
                out.append(('c', r.randrange(earlier)))
            elif roll < 0.5 and may_write and self.globals[g] in ('var', 'list'):
                out.append(('w', g))
            elif roll < 0.9:
                out.append(('r', g))
        return out

    def statement(self, act):
        kind, x = act
        if kind == 'c':
            return f'acc = acc + f{x}()'
        what = self.globals[x]
        if kind == 'w':
            return f'g{x}.push(acc)' if what == 'list' else f'g{x} = g{x} + 1'
        if what == 'list':
            return f'acc = acc + g{x}.len()'
        if what == 'fnval':
            return f'acc = acc + g{x}()'
        return f'acc = acc + g{x}'

    def body(self, acts, pad):
        lines = [f'{pad}var acc = 1'] + [pad + self.statement(a) for a in acts] + [f'{pad}return acc']
        return '\n'.join(lines)

    def library(self):
        out = []
        for i, what in enumerate(self.globals):
            if what == 'list':
                out.append(f'var g{i}: [Int] = [{i}]')
            elif what == 'fnval':
                out.append(f'val g{i}: func() -> Int = func() -> Int {{ return {i} }}')
            else:
                out.append(f'{"val" if what == "val" else "var"} g{i}: Int = {i}')
        for i, (public, acts) in enumerate(self.funcs):
            out.append(f'{"pub " if public else ""}func f{i}() -> Int {{\n{self.body(acts, "    ")}\n}}')
        out.append('pub object Gauge {\n    pub val k: Int')
        for i, acts in enumerate(self.methods):
            out.append(f'    pub readonly func m{i}() -> Int {{\n{self.body(acts, "        ")}\n    }}')
        out.append('}')
        return '\n'.join(out) + '\n'

    def verdict(self, unit):
        """(with the stub, with the source): is a task that calls `unit` rejected."""
        rd, wr = self.reads[unit], self.writes[unit]
        named = {g for g in rd if self.globals[g] != 'val'}
        # A global that holds a function is read by calling it: a function
        # value the caller cannot follow, of a plain `func` type, which a
        # task may not call whatever the function does (#1763). The stub
        # says so too (`calls-unfollowed`), beside naming the global.
        called = {g for g in rd if self.globals[g] == 'fnval'}
        return bool(wr or named), bool(wr or (rd & self.written) or called)

    def consumer(self, tests):
        r, r2 = self.r, self.r2
        out = []
        self.expect = []
        publics = [i for i, (public, _) in enumerate(self.funcs) if public]
        own = {}   # library global index -> does a task that reads the consumer's own get rejected
        if self.same_name:
            for g in range(len(self.globals)):
                roll = r2.random()
                if roll < 0.25:
                    out.append(f'val g{g} = Mutex(0)')
                elif roll < 0.45:
                    out.append(f'val g{g}: Int = 3')
                    out.append(f'func own{g}() -> Int {{ return g{g} }}')
                    own[g] = False
                elif roll < 0.8:
                    writer = r2.random() < 0.5
                    out.append(f'var g{g}: Int = 3')
                    out.append(f'func own{g}() -> Int {{ return g{g} }}')
                    if writer:
                        out.append(f'func set{g}() {{ g{g} = g{g} + 1 }}')
                    own[g] = writer
        for t in range(tests):
            form = r.choice(['direct', 'direct', 'wrapped', 'method', 'parallel'])
            if form == 'method':
                m = r.randrange(len(self.methods))
                unit = len(self.funcs) + m
                call = f'b.m{m}()'
            else:
                unit = r.choice(publics)
                call = f'f{unit}()'
            stub, source = self.verdict(unit)
            if form == 'wrapped':
                out.append(f'func w{t}() -> Int {{ return f{unit}() + 1 }}')
                call = f'w{t}()'
            if own and r2.random() < 0.4:
                g = r2.choice(sorted(own))
                if r2.random() < 0.5:
                    call = f'own{g}()'
                    stub = own[g]
                else:
                    call = f'own{g}() + {call}'
                    stub = stub or own[g]
            self.expect.append((stub, source))
            lines = ['//iron:borrow', f'func t{t}() {{']
            if form == 'method':
                lines.append('    val b = Gauge(1)')
            if form == 'parallel':
                lines += ['    for i in range(2) parallel {', f'        val n = {call} -- t{t}', '    }']
            else:
                lines.append(f'    val h = spawn("t{t}") {{ return {call} }} -- t{t}')
                if r.random() < 0.5:
                    lines.append(f'    val k = f{r.choice(publics)}()')
                lines.append('    println("{await h}")')
            lines.append('}')
            out.append('\n'.join(lines))
        out.append('func main() {\n' + '\n'.join(f'    t{i}()' for i in range(tests)) + '\n}\n')
        return '\n'.join(out)


def verdicts(log):
    """The tests E0380 is reported in, and the lines of any other error."""
    found, stray = set(), []
    code = None
    for line in log.splitlines():
        m = re.match(r'error\[(E\d+)\]', line)
        if m:
            code = m.group(1)
            if code != 'E0380':
                stray.append(line)
            continue
        m = re.search(r'\| .* -- t(\d+)\s*$', line)
        if m and code == 'E0380':
            found.add(int(m.group(1)))
            code = None
    return found, stray


def run(cmd, cwd):
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr


def one(iron, ironc, work, seed, same_name=False, tests=12):
    d = os.path.join(work, f'seed{seed}')
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(os.path.join(d, 'lib', 'src'))
    g = Gen(seed, same_name)
    lib = g.library()
    app = g.consumer(tests)
    with open(os.path.join(d, 'lib', 'iron.toml'), 'w') as f:
        f.write('[package]\nname = "gen"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(d, 'lib', 'src', 'lib.iron'), 'w') as f:
        f.write(lib)
    with open(os.path.join(d, 'app.iron'), 'w') as f:
        f.write(app)
    env_path = os.path.dirname(iron) + os.pathsep + os.environ.get('PATH', '')
    p = subprocess.run([iron, 'build', '--borrow-check=off'], cwd=os.path.join(d, 'lib'), capture_output=True, text=True,
                       timeout=300, env=dict(os.environ, PATH=env_path))
    if p.returncode != 0:
        return f'seed {seed}: the library does not build\n{p.stdout}{p.stderr}'
    stub = open(os.path.join(d, 'lib', 'target', 'gen.iron-stub')).read()
    with open(os.path.join(d, 'package.iron'), 'w') as f:
        f.write(f'-- @file: "gen.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n{stub}'
                f'-- @file: "app.iron" @line: 1\n{app}')
    sides = [('stub', [ironc, 'check', '--borrow-check=off', '--packed-source', 'package.iron'], 0)]
    if not same_name:
        with open(os.path.join(d, 'vendored.iron'), 'w') as f:
            f.write(lib + '\n' + app)
        sides.append(('source', [ironc, 'check', '--borrow-check=off', 'vendored.iron'], 1))
    lines = []
    counts = [0, 0, 0]
    for side, cmd, which in sides:
        found, stray = verdicts(run(cmd, d)[1])
        if stray:
            return f'seed {seed}: the generated program has another error ({side}): {stray[:3]}\n(kept in {d})'
        for t in range(tests):
            want = g.expect[t][which]
            if (t in found) != want:
                lines.append(f'  t{t} with the {side}: {"rejected" if t in found else "accepted"}, '
                             f'the model says {"rejected" if want else "accepted"}')
    if lines:
        return '\n'.join([f'seed {seed}: not the verdict of the model (kept in {d})'] + lines)
    for stub_rejects, source_rejects in g.expect:
        counts[0] += stub_rejects
        counts[1] += not stub_rejects
        counts[2] += stub_rejects and not source_rejects and not same_name
    shutil.rmtree(d, ignore_errors=True)
    return counts


def main():
    iron, work, first, last = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    same_name = '--same-name' in sys.argv[5:]
    iron = os.path.abspath(iron)
    ironc = os.path.join(os.path.dirname(iron), 'ironc')
    os.makedirs(work, exist_ok=True)
    rejected = accepted = stub_only = 0
    failures = []
    for seed in range(first, last + 1):
        res = one(iron, ironc, work, seed, same_name)
        if isinstance(res, str):
            failures.append(res)
            print(res)
        else:
            rejected += res[0]
            accepted += res[1]
            stub_only += res[2]
    if failures:
        print(f'FAIL: {len(failures)} of {last - first + 1} seeds')
        return 1
    tail = ('checked against the stub' if same_name else
            f'as the model says with the stub and with the source; {stub_only} rejected with the stub only')
    print(f'stub_thread_fuzz OK: seeds {first}-{last}{" --same-name" if same_name else ""}, '
          f'{rejected} tasks rejected and {accepted} accepted, {tail}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
